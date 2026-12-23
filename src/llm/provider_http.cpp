#include "llm/provider_internal.h"
#include "llm/protocol_wire.h"
#include "llm/provider_catalog.h"
#include "llm/provider_login.h"
#include "llm/extended_protocols.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/log.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "base/utf.h"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <poll.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace dsh::llm::detail {

class HttpLlmProvider final : public ILlmProvider {
public:
  HttpLlmProvider(compat::ModelRouteProfile profile,
                  std::shared_ptr<net::IHttpTransport> transport,
                  std::shared_ptr<compat::CredentialStore> credentials,
                  std::shared_ptr<account::DeepSeekAccountService> account = nullptr,
                  DeepSeekAuthOrder auth_order = DeepSeekAuthOrder::ApiKeyOnly,
                  RetryPolicy retry = {},
                  std::shared_ptr<compat::AttachmentStore> attachments = nullptr,
                  std::filesystem::path dsh_home = {},
                  std::shared_ptr<DsFilesService> files_service = nullptr,
                  std::shared_ptr<DsModelsCatalog> models_catalog = nullptr,
                  std::function<void(const std::vector<compat::ModelDefinition>&)> on_catalog_updated = nullptr)
      : profile_(std::move(profile)),
        transport_(std::move(transport)),
        credentials_(std::move(credentials)),
        account_(std::move(account)),
        auth_order_(auth_order),
        retry_(std::move(retry)),
        attachments_(std::move(attachments)),
        dsh_home_(std::move(dsh_home)),
        files_service_(std::move(files_service)),
        models_catalog_(std::move(models_catalog)),
        on_catalog_updated_(std::move(on_catalog_updated)) {}

  void setModels(std::vector<compat::ModelDefinition> models) {
    std::unique_lock lk(models_mu_);
    profile_.models = std::move(models);
  }

  void setAttachmentContext(std::shared_ptr<compat::AttachmentStore> attachments,
                            std::filesystem::path dsh_home,
                            std::shared_ptr<DsFilesService> files_service,
                            std::shared_ptr<DsModelsCatalog> models_catalog) {
    std::unique_lock lk(models_mu_);
    attachments_ = std::move(attachments);
    dsh_home_ = std::move(dsh_home);
    files_service_ = std::move(files_service);
    models_catalog_ = std::move(models_catalog);
  }

  ProviderInfo info() const override {
    std::shared_lock lk(models_mu_);
    ProviderInfo pi;
    pi.id = profile_.provider_id;
    pi.display_name = profile_.display_name.empty() ? profile_.provider_id : profile_.display_name;
    pi.protocol = profile_.protocol;
    pi.models = profile_.models;
    if (!profile_.models.empty() && profile_.models.front().context_window > 0) {
      pi.default_context_window = profile_.models.front().context_window;
    }
    return pi;
  }

  RetryPolicy retryPolicy() const override { return retry_; }

  bool supportsDeepSeekSessionLogUpload() const noexcept override {
    return profile_.protocol == "deepseek-messages" &&
           detail::isOfficialDeepSeekHttpsUrl(profile_.base_url);
  }

  Result<void> generateStream(const GenerateRequest& req,
                              const ChunkCallback& on_chunk,
                              std::stop_token stop) override {
    GenerateRequest effective_req = req;
    // 在各协议序列化前统一将 File 附件块投影为只读路径句柄文本
    projectFilesToText(effective_req.messages, effective_req.resolve_file_world_path);
    compat::ModelDefinition matched_model;
    bool has_matched_model = false;
    std::shared_ptr<compat::AttachmentStore> cur_att;
    std::filesystem::path cur_home;
    std::shared_ptr<DsFilesService> cur_files;
    std::shared_ptr<DsModelsCatalog> cur_cat;
    {
      std::shared_lock lk(models_mu_);
      cur_att = attachments_;
      cur_home = dsh_home_;
      cur_files = files_service_;
      cur_cat = models_catalog_;
      for (const auto& m : profile_.models) {
        if (m.id == req.selection.model) {
          matched_model = m;
          has_matched_model = true;
          break;
        }
      }
    }
    const compat::ModelDefinition* mdef = has_matched_model ? &matched_model : nullptr;
    const bool model_disables_reasoning =
        (mdef != nullptr && mdef->reasoning_efforts_specified && !mdef->has_reasoning_efforts);
    if (mdef != nullptr && mdef->max_tokens > 0 && effective_req.selection.max_tokens > mdef->max_tokens) {
      effective_req.selection.max_tokens = mdef->max_tokens;
    }

    // 内置目录的逐模型方言/模型级 baseUrl/请求头来自 pi-ai 1.9.0 快照；自定义路由仍只使用 profile 字段。
    const CatalogProviderSpec* catalog_provider = findBuiltinProviderSpec(profile_.provider_id);
    const CatalogModelSpec* catalog_model =
        catalog_provider ? findBuiltinModelSpec(*catalog_provider, effective_req.selection.model) : nullptr;
    // rc.4 语义：route 显式声明的 api 覆盖该路由所有模型；未显式声明（api_explicit=false）则每个目录模型走自己的协议。
    // 兼容层会把缺省 protocol 归一为 openai-completions，故必须依据 api_explicit 而不是 protocol 是否为空来判断。
    const bool route_protocol_override = profile_.api_explicit && !profile_.protocol.empty();
    const std::string wire_protocol =
        route_protocol_override
            ? profile_.protocol
            : (catalog_model != nullptr && !catalog_model->protocol.empty() ? catalog_model->protocol : profile_.protocol);
    if (!isSupportedCatalogProtocol(wire_protocol)) {
      return Error::make(ErrorDomain::Llm, "UNSUPPORTED_PROTOCOL",
                         "Provider '" + profile_.provider_id + "' model '" + effective_req.selection.model +
                             "' uses pi-ai protocol '" + wire_protocol +
                             "', which this build does not implement yet",
                         false);
    }
    if (!profile_.transport.empty() && profile_.transport != "sse" && profile_.transport != "auto") {
      return Error::make(ErrorDomain::Llm, "UNSUPPORTED_TRANSPORT",
                         "Provider '" + profile_.provider_id + "' requests transport '" + profile_.transport +
                             "'; this build only implements SSE streaming",
                         false);
    }
    const bool is_azure_provider = (catalog_provider != nullptr && catalog_provider->auth == CatalogAuth::Azure);
    const bool is_azure_responses = (wire_protocol == "azure-openai-responses");
    const bool is_deepseek_messages = (wire_protocol == "deepseek-messages");
    const bool is_messages_proto = (is_deepseek_messages || wire_protocol == "anthropic-messages");
    const bool is_responses_proto = (wire_protocol == "openai-responses" || is_azure_responses);
    const bool is_gemini_proto = (wire_protocol == "google-generative-ai");
    const bool is_vertex_proto = (wire_protocol == "google-vertex");
    const bool is_bedrock_proto = (wire_protocol == "bedrock-converse-stream");
    const bool is_mistral_proto = (wire_protocol == "mistral-conversations");
    const bool is_codex_proto = (wire_protocol == "openai-codex-responses");
    const bool is_pi_messages_proto = (wire_protocol == "pi-messages");
    const bool is_interactions_proto = (wire_protocol == "google-interactions");

    // rc.4 的 baseURLEnv / {ENV} 占位符只读进程环境变量：不能从 .credentials.yaml 取同名的托管凭据（如 AZURE_OPENAI_API_KEY 之类的误用）。
    auto resolveEnvVar = [&](std::string_view name) -> std::string {
      if (name.empty()) return {};
      const std::string key(name);
      // Cloudflare 的 api-key 记录可携带 env 映射（账号 / 网关 ID）；pi-ai 把记录里的 env 并入该 provider 的解析环境
      if (credentials_ && (profile_.provider_id == "cloudflare-workers-ai" ||
                           profile_.provider_id == "cloudflare-ai-gateway")) {
        auto rec_env = credentials_->readApiKeyRecordEnv("llm-pi-ai/" + profile_.provider_id);
        if (rec_env) {
          for (const auto& kv : rec_env.value()) {
            if (kv.first == key) return kv.second;
          }
        } else {
          DSH_LOG_WARN("llm", "Provider=" + profile_.provider_id + " api-key record env read failed: " +
                                  rec_env.error().message);
        }
      }
      const char* value = std::getenv(key.c_str());
      return value != nullptr ? std::string(value) : std::string{};
    };
    // 认证环境同时看 CredentialStore（.credentials.yaml/.env 图层）与进程环境；rc.4 authContext 先解析凭据层。
    auto resolveAuthEnv = [&](std::string_view name) -> std::string {
      if (name.empty()) return {};
      const std::string key(name);
      if (credentials_) {
        auto cred = credentials_->resolve(key);
        if (cred && cred.value().has_value() && !cred.value()->secret.empty()) {
          return std::string(cred.value()->secret.expose());
        }
      }
      // Bedrock / Vertex 的 api-key 记录可携带 env 映射（AWS_PROFILE、GOOGLE_CLOUD_PROJECT 等）；
      // pi-ai 的对应 provider 把 credential.env 放在 ambient 环境之前（如 credential?.env?.AWS_PROFILE ?? env）。
      if (credentials_ && (profile_.provider_id == "amazon-bedrock" || profile_.provider_id == "google-vertex")) {
        auto rec_env = credentials_->readApiKeyRecordEnv("llm-pi-ai/" + profile_.provider_id);
        if (rec_env) {
          for (const auto& kv : rec_env.value()) {
            if (kv.first == key) return kv.second;
          }
        } else {
          DSH_LOG_WARN("llm", "Provider=" + profile_.provider_id + " api-key record env read failed: " +
                                  rec_env.error().message);
        }
      }
      const char* value = std::getenv(key.c_str());
      return value != nullptr ? std::string(value) : std::string{};
    };
    // AWS_PROFILE 的共享凭据/config（凭证链在显式 AWS_PROFILE 时跳过 env AK/SK，与 AWS SDK 一致）。
    auto loadAwsProfileByName = [&](const std::string& profile_name) {
      std::string home = resolveAuthEnv("USERPROFILE");
      if (home.empty()) home = resolveAuthEnv("HOME");
      const std::filesystem::path base = home.empty() ? std::filesystem::path{} : std::filesystem::path(home) / ".aws";
      std::string cred_file = resolveAuthEnv("AWS_SHARED_CREDENTIALS_FILE");
      std::string config_file = resolveAuthEnv("AWS_CONFIG_FILE");
      if (cred_file.empty() && !base.empty()) cred_file = (base / "credentials").string();
      if (config_file.empty() && !base.empty()) config_file = (base / "config").string();
      return loadAwsNamedProfile(profile_name, cred_file, config_file);
    };
    auto loadAwsProfile = [&]() { return loadAwsProfileByName(resolveAuthEnv("AWS_PROFILE")); };
    std::string missing_base_url_env;
    auto expandBaseUrlEnv = [&](std::string url) -> std::string {
      const std::pair<const char*, const char*> placeholders[] = {
          {"{CLOUDFLARE_ACCOUNT_ID}", "CLOUDFLARE_ACCOUNT_ID"},
          {"{CLOUDFLARE_GATEWAY_ID}", "CLOUDFLARE_GATEWAY_ID"},
          {"{location}", "GOOGLE_CLOUD_LOCATION"},
      };
      for (const auto& [token, env_name] : placeholders) {
        const std::string marker(token);
        size_t pos = url.find(marker);
        if (pos == std::string::npos) continue;
        const std::string value = resolveEnvVar(env_name);
        if (value.empty()) {
          missing_base_url_env = env_name;
          return {};
        }
        while (pos != std::string::npos) {
          url.replace(pos, marker.size(), value);
          pos = url.find(marker, pos + value.size());
        }
      }
      return url;
    };

    std::string route_base_url = profile_.base_url;
    bool use_catalog_model_base = false;
    if (catalog_provider != nullptr) {
      // rc.4 目录路由未写 baseURL 时沿用已安装目录的端点（逐模型 baseUrl）；DSH-N 设置页会把目录默认值
      // 预填进 base_url，因此与 defaultBaseURL 相同的值同样按“未自定义”处理。
      const bool unset_or_default = profile_.base_url.empty() ||
                                    (!is_azure_provider && profile_.base_url == catalog_provider->default_base_url);
      if (is_azure_provider) {
        if (profile_.base_url.empty()) {
          route_base_url = resolveEnvVar("AZURE_OPENAI_BASE_URL");
          if (route_base_url.empty()) {
            const std::string resource = resolveEnvVar("AZURE_OPENAI_RESOURCE_NAME");
            if (!resource.empty()) route_base_url = "https://" + resource + ".openai.azure.com/openai/v1";
          }
        }
      } else if (unset_or_default && catalog_model != nullptr && !catalog_model->base_url.empty() && !is_vertex_proto) {
        route_base_url = expandBaseUrlEnv(catalog_model->base_url);
        if (!missing_base_url_env.empty()) {
          return Error::make(ErrorDomain::Llm, "MISSING_BASE_URL_ENV",
                             "Provider '" + profile_.provider_id + "' needs environment variable '" +
                                 missing_base_url_env + "' to resolve its base URL",
                             false);
        }
        use_catalog_model_base = true;
      } else if (route_base_url.empty()) {
        route_base_url = catalog_provider->default_base_url;
        use_catalog_model_base = true;
      }
    }
    if (is_azure_provider) {
      if (route_base_url.empty()) {
        return Error::make(ErrorDomain::Llm, "AZURE_BASE_URL_MISSING",
                           "Azure OpenAI base URL is required: set AZURE_OPENAI_BASE_URL or AZURE_OPENAI_RESOURCE_NAME",
                           false);
      }
      route_base_url = normalizeAzureBaseUrl(std::move(route_base_url));
    }

    compat::ModelRouteProfile effective_profile = profile_;
    effective_profile.protocol = wire_protocol;
    effective_profile.base_url = route_base_url;
    if (effective_profile.thinking_format.empty() && catalog_model != nullptr) {
      effective_profile.thinking_format = catalog_model->thinking_format;
    }
    std::string endpoint;
    if (is_azure_provider) {
      // Azure 的 base URL 可能带查询串（如 api-version 或代理参数）：只在路径部分追加协议路径，再合并原查询。
      const size_t qpos = route_base_url.find_first_of("?#");
      std::string path_part = qpos == std::string::npos ? route_base_url : route_base_url.substr(0, qpos);
      const std::string suffix_part = qpos == std::string::npos ? std::string{} : route_base_url.substr(qpos);
      while (!path_part.empty() && path_part.back() == '/') path_part.pop_back();
      if (is_azure_responses) {
        if (!path_part.ends_with("/responses")) path_part += "/responses";
        std::string api_version = resolveEnvVar("AZURE_OPENAI_API_VERSION");
        if (api_version.empty()) api_version = "v1";
        if (suffix_part.empty()) {
          endpoint = path_part + "?api-version=" + api_version;
        } else if (suffix_part.find("api-version=") != std::string::npos) {
          endpoint = path_part + suffix_part;
        } else {
          endpoint = path_part + suffix_part + (suffix_part.find('?') != std::string::npos ? "&" : "?") +
                     "api-version=" + api_version;
        }
      } else {
        // 对齐 pi-ai azure openai-completions：generic OpenAI SDK 直接 base + /chat/completions，模型字段即部署名。
        if (!path_part.ends_with("/chat/completions")) path_part += "/chat/completions";
        endpoint = path_part + suffix_part;
      }
    } else if (use_catalog_model_base) {
      // pi-ai 的 SDK 以模型的 baseUrl 字面值为前缀追加协议路径（OpenAI SDK 不再补 /v1；Copilot 无版本前缀）。
      endpoint = route_base_url;
      while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
      if (wire_protocol == "openai-responses") {
        if (!endpoint.ends_with("/responses")) endpoint += "/responses";
      } else if (wire_protocol == "openai-completions") {
        if (!endpoint.ends_with("/chat/completions")) endpoint += "/chat/completions";
      } else {
        endpoint = detail::resolveRouteEndpoint(effective_profile, effective_req.selection.model);
      }
    } else {
      endpoint = detail::resolveRouteEndpoint(effective_profile, effective_req.selection.model);
    }
    std::string bedrock_region;
    bool vertex_use_adc = false;
    std::string vertex_adc_path;
    std::string vertex_project;
    std::string vertex_project_error;
    std::string vertex_location;
    nlohmann::json vertex_adc_json;
    if (is_vertex_proto) {
      auto hasCredentialValue = [&](std::string_view ref) -> bool {
        if (ref.empty()) return false;
        const std::string name(ref);
        if (!resolveAuthEnv(ref).empty()) return true;
        if (!credentials_) return false;
        auto cred = credentials_->resolve(name);
        return cred && cred.value().has_value() && !cred.value()->secret.empty();
      };
      // 交互式 api-key 登录写入的记录（records.llm-pi-ai/google-vertex）也算 api key，不能回退到 ADC
      bool has_record_api_key = false;
      if (credentials_) {
        auto rec_key = credentials_->readApiKeyRecord("llm-pi-ai/google-vertex");
        if (!rec_key) return rec_key.error();
        has_record_api_key = rec_key.value().has_value() && !rec_key.value()->empty();
      }
      const bool has_api_key = has_record_api_key || hasCredentialValue(profile_.api_key_env) ||
                               hasCredentialValue("GOOGLE_CLOUD_API_KEY");
      std::string home = resolveAuthEnv("USERPROFILE");
      if (home.empty()) home = resolveAuthEnv("HOME");
      vertex_adc_path = resolveAuthEnv("GOOGLE_APPLICATION_CREDENTIALS");
      if (vertex_adc_path.empty()) {
        if (!home.empty()) {
          const std::filesystem::path candidate =
              std::filesystem::path(home) / ".config" / "gcloud" / "application_default_credentials.json";
          if (std::filesystem::exists(candidate)) vertex_adc_path = candidate.string();
        }
        if (vertex_adc_path.empty()) {
          const std::string appdata = resolveAuthEnv("APPDATA");
          if (!appdata.empty()) {
            const std::filesystem::path candidate =
                std::filesystem::path(appdata) / "gcloud" / "application_default_credentials.json";
            if (std::filesystem::exists(candidate)) vertex_adc_path = candidate.string();
          }
        }
      }
      std::string adc_text;
      if (!vertex_adc_path.empty()) adc_text = readTextFile(vertex_adc_path);
      if (!adc_text.empty()) {
        vertex_adc_json = nlohmann::json::parse(adc_text.begin(), adc_text.end(), nullptr, false);
        if (vertex_adc_json.is_discarded()) vertex_adc_json = nlohmann::json::object();
      }
      vertex_use_adc = !has_api_key &&
                       (!resolveAuthEnv("GOOGLE_OAUTH_ACCESS_TOKEN").empty() || vertex_adc_json.is_object());
      // 无显式令牌/ADC 文件时按 google-auth ADC 语义回退 GCE metadata server（令牌在下方获取阶段实读）。
      // 显式 GOOGLE_APPLICATION_CREDENTIALS 缺失/不可读时不回退 GCE metadata（google-auth 显式 ADC 失败即失败）。
      const bool vertex_gce_metadata = !vertex_use_adc && !has_api_key && transport_ != nullptr &&
                                       resolveAuthEnv("GOOGLE_APPLICATION_CREDENTIALS").empty();
      vertex_use_adc = vertex_use_adc || vertex_gce_metadata;
      if (vertex_use_adc) {
        vertex_project = resolveAuthEnv("GOOGLE_CLOUD_PROJECT");
        if (vertex_project.empty()) vertex_project = resolveAuthEnv("GCLOUD_PROJECT");
        if (vertex_project.empty() && vertex_adc_json.is_object()) {
          vertex_project = jsonStrOr(vertex_adc_json, "project_id");
          if (vertex_project.empty()) vertex_project = jsonStrOr(vertex_adc_json, "quota_project_id");
        }
        if (vertex_project.empty() && vertex_gce_metadata) {
          auto project_or = googleGceMetadataProjectId(transport_.get(), stop, resolveAuthEnv);
          if (project_or) vertex_project = project_or.value();
          else vertex_project_error = project_or.error().message;
        }
        vertex_location = resolveAuthEnv("GOOGLE_CLOUD_LOCATION");
        if (vertex_project.empty() || vertex_location.empty()) {
          return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                             "Vertex AI ADC requires GOOGLE_CLOUD_PROJECT and GOOGLE_CLOUD_LOCATION" +
                                 (vertex_project_error.empty() ? std::string{}
                                                               : " (GCE metadata project: " + vertex_project_error + ")"),
                             false);
        }
      }
      // Vertex 的 API key（Express）模式忽略目录里的 {location} 主机占位符，走全局 aiplatform 端点；
      // 自定义 baseUrl 按 @google/genai 的 COLLECTION 语义直接拼到 publishers/google/models 之前。
      std::string custom = profile_.base_url;
      if (catalog_provider != nullptr && custom == catalog_provider->default_base_url) custom.clear();
      std::string base;
      if (vertex_use_adc) {
        base = custom.empty()
                   ? (vertex_location == "global"
                          ? std::string{"https://aiplatform.googleapis.com"}
                          : (vertex_location == "us" || vertex_location == "eu")
                                ? "https://aiplatform." + vertex_location + ".rep.googleapis.com"
                                : "https://" + vertex_location + "-aiplatform.googleapis.com")
                   : trimAsciiCopy(custom);
      } else {
        base = custom.empty() ? std::string{"https://aiplatform.googleapis.com"} : trimAsciiCopy(custom);
      }
      while (!base.empty() && base.back() == '/') base.pop_back();
      bool has_version = false;
      const size_t scheme = base.find("://");
      const size_t path_start = scheme == std::string::npos ? 0 : base.find('/', scheme + 3);
      if (path_start != std::string::npos) {
        const std::string path = base.substr(path_start);
        for (size_t pos = 0; pos < path.size();) {
          while (pos < path.size() && path[pos] == '/') ++pos;
          const size_t end = pos < path.size() ? path.find('/', pos) : std::string::npos;
          const std::string seg = path.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
          if (seg.size() >= 2 && seg[0] == 'v' && std::isdigit(static_cast<unsigned char>(seg[1])) &&
              seg.find_first_not_of("0123456789beta", 1) == std::string::npos) { has_version = true; break; }
          if (end == std::string::npos) break;
          pos = end;
        }
      }
      if (!has_version) base += "/v1";
      if (vertex_use_adc) {
        endpoint = base + "/projects/" + formUrlEncode(vertex_project) + "/locations/" +
                   formUrlEncode(vertex_location) + "/publishers/google/models/" +
                   effective_req.selection.model + ":streamGenerateContent?alt=sse";
      } else {
        endpoint = base + "/publishers/google/models/" + effective_req.selection.model + ":streamGenerateContent?alt=sse";
      }
    } else if (is_bedrock_proto) {
      const std::string env_region = [&] {
        std::string r = resolveAuthEnv("AWS_REGION");
        if (r.empty()) r = resolveAuthEnv("AWS_DEFAULT_REGION");
        if (r.empty()) r = loadAwsProfile().region;
        return r;
      }();
      std::string base;
      const bool custom_base = !profile_.base_url.empty() &&
                               (catalog_provider == nullptr || profile_.base_url != catalog_provider->default_base_url);
      if (custom_base) {
        base = trimAsciiCopy(profile_.base_url);
      } else if (!env_region.empty()) {
        base = "https://bedrock-runtime." + env_region + ".amazonaws.com";
      } else if (catalog_model != nullptr && !catalog_model->base_url.empty()) {
        base = catalog_model->base_url;
      } else {
        base = "https://bedrock-runtime.us-east-1.amazonaws.com";
      }
      while (!base.empty() && base.back() == '/') base.pop_back();
      bedrock_region = detail::bedrockArnRegion(effective_req.selection.model);
      if (bedrock_region.empty()) bedrock_region = env_region;
      if (bedrock_region.empty()) bedrock_region = detail::bedrockEndpointRegion(base);
      if (bedrock_region.empty()) bedrock_region = "us-east-1";
      endpoint = base + "/model/" + detail::awsEndpointEncode(effective_req.selection.model) + "/converse-stream";
    } else if (is_mistral_proto) {
      while (!route_base_url.empty() && route_base_url.back() == '/') route_base_url.pop_back();
      endpoint = route_base_url + "/v1/chat/completions";
    } else if (is_codex_proto) {
      std::string base = trimAsciiCopy(route_base_url);
      while (!base.empty() && base.back() == '/') base.pop_back();
      if (base.ends_with("/codex/responses")) endpoint = base;
      else if (base.ends_with("/codex")) endpoint = base + "/responses";
      else endpoint = base + "/codex/responses";
    } else if (is_pi_messages_proto) {
      std::string base = trimAsciiCopy(route_base_url);
      while (!base.empty() && base.back() == '/') base.pop_back();
      endpoint = base + "/messages";
    } else if (is_interactions_proto) {
      std::string base = trimAsciiCopy(route_base_url);
      while (!base.empty() && base.back() == '/') base.pop_back();
      endpoint = base + "/interactions:createPerUserQuota";
    }
    const std::string effective_thinking_format =
        detail::resolveEffectiveThinkingFormat(effective_profile, endpoint, model_disables_reasoning);
    const detail::ReasoningWireSpec reasoning_spec = detail::resolveReasoningWireSpec(
        wire_protocol, effective_thinking_format, mdef, effective_req.selection.reasoning_effort);

    // 对齐原版 deepseek-auth：先行解析鉴权头（同时服务于 Files API 预上传与 /models 动态目录刷新）
    bool used_account_token = false;
    SecretString resolved_secret;
    std::string resolved_env_ref;  // 实际命中的凭据引用名（决定 Anthropic 令牌走 Bearer 还是 x-api-key）
    const bool is_official_ds = (account_ != nullptr && account_->isOfficialInferenceUrl(endpoint));
    const bool allow_account_here = (auth_order_ != DeepSeekAuthOrder::ApiKeyOnly && is_official_ds);

    auto tryResolveAccount = [&]() -> Result<bool> {
      if (!allow_account_here) return false;
      auto tok = account_->resolveAccountToken();
      if (!tok) return tok.error();
      if (tok.value().has_value() && !tok.value()->empty()) {
        resolved_secret = std::move(*tok.value());
        used_account_token = true;
        return true;
      }
      return false;
    };

    bool used_oauth_grant = false;
    auto tryResolveOneRef = [&](std::string_view ref) -> Result<bool> {
      if (!credentials_ || ref.empty()) return false;
      auto cred_res = credentials_->resolve(ref);
      if (!cred_res) return cred_res.error();
      if (cred_res.value().has_value() && !cred_res.value()->secret.empty()) {
        resolved_secret = std::move(cred_res.value()->secret);
        resolved_env_ref = std::string(ref);
        used_account_token = false;
        return true;
      }
      return false;
    };
    auto tryResolveApiKey = [&]() -> Result<bool> {
      if (!credentials_) return false;
      // 解析顺序对齐 pi-ai auth/resolve.js：已存凭据（records 里的 OAuth grant）优先，
      // 只有没有存储时才查 env / api-key 引用；否则环境里的 key 会静默遮蔽刚登录的 OAuth。
      if (profile_.provider_id == "github-copilot" || profile_.provider_id == "openai-codex" ||
          profile_.provider_id == "xai" || profile_.provider_id == "kimi-coding" ||
          profile_.provider_id == "openrouter" || profile_.provider_id == "meta" ||
          profile_.provider_id == "anthropic" || profile_.provider_id == "radius") {
        auto access = oauthGrantAccessToken(*credentials_, profile_.provider_id, transport_.get(), stop);
        if (!access) return access.error();
        if (access.value().has_value()) {
          resolved_secret = SecretString(*access.value());
          resolved_env_ref.clear();
          used_account_token = false;
          used_oauth_grant = true;
          return true;
        }
      }
      // 交互式 api-key 登录写入的 kind: api-key 记录（records.llm-pi-ai/<provider>）也属于已存凭据，
      // 同样排在 env 引用之前（pi-ai resolve：credential 的 key 优先于环境变量）。
      {
        auto key_rec = credentials_->readApiKeyRecord("llm-pi-ai/" + profile_.provider_id);
        if (!key_rec) return key_rec.error();
        if (key_rec.value().has_value() && !key_rec.value()->empty()) {
          resolved_secret = SecretString(*key_rec.value());
          resolved_env_ref.clear();
          used_account_token = false;
          return true;
        }
      }
      // 显式凭据引用优先，其次按 provider-data 顺序尝试目录回退变量，使 env_fallbacks 真正参与运行期解析。
      if (!profile_.api_key_env.empty()) {
        auto ok = tryResolveOneRef(profile_.api_key_env);
        if (!ok || ok.value()) return ok;
      }
      if (catalog_provider != nullptr) {
        for (const auto& ref : catalog_provider->credential_envs) {
          if (ref == profile_.api_key_env) continue;
          auto ok = tryResolveOneRef(ref);
          if (!ok || ok.value()) return ok;
        }
      }
      return false;
    };

    bool used_aws_sigv4 = false;
    bool skip_aws_auth = false;
    bool used_google_adc = false;
    std::string google_adc_token;
    std::string aws_access_key;
    std::string aws_secret_key;
    std::string aws_session_token;
    auto tryResolveRefValue = [&](std::string_view ref, std::string& out) -> Result<bool> {
      if (!credentials_ || ref.empty()) return false;
      auto cred = credentials_->resolve(ref);
      if (!cred) return cred.error();
      if (cred.value().has_value() && !cred.value()->secret.empty()) {
      out = std::string(cred.value()->secret.expose());
        return true;
      }
      return false;
    };
    if (vertex_use_adc) {
      used_google_adc = true;
      google_adc_token = resolveAuthEnv("GOOGLE_OAUTH_ACCESS_TOKEN");
      if (google_adc_token.empty() && vertex_adc_json.is_object()) {
        const std::string adc_cache_source =
            "google-adc|" + vertex_adc_path + "|" + jsonStrOr(vertex_adc_json, "type");
        if (auto cached = lookupGoogleAccessTokenCache(adc_cache_source)) google_adc_token = *cached;
        if (google_adc_token.empty()) {
        auto base64UrlString = [](std::string_view value) {
          return crypto::toBase64Url(std::span<const uint8_t>(
              reinterpret_cast<const uint8_t*>(value.data()), value.size()));
        };
        const std::string type = jsonStrOr(vertex_adc_json, "type");
        const int64_t adc_now = unixNowSeconds();
        int64_t adc_expires_at = 0;
        std::string token_uri = jsonStrOr(vertex_adc_json, "token_uri");
        if (token_uri.empty()) token_uri = "https://oauth2.googleapis.com/token";
        net::HttpRequest token_req;
        token_req.method = "POST";
        token_req.url = token_uri;
        token_req.headers.emplace_back("Accept", "application/json");
        token_req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
        token_req.connect_timeout_ms = 8'000;
        token_req.idle_timeout_ms = 12'000;
        token_req.allow_redirects = false;
        bool recognized = true;
        if (type == "service_account") {
          const std::string client_email = jsonStrOr(vertex_adc_json, "client_email");
          const std::string private_key = jsonStrOr(vertex_adc_json, "private_key");
          if (client_email.empty() || private_key.empty()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google service account credentials are missing client_email or private_key", false);
          }
          nlohmann::json header = {{"alg", "RS256"}, {"typ", "JWT"}};
          const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch()).count();
          nlohmann::json claims = {
              {"iss", client_email},
              {"scope", "https://www.googleapis.com/auth/cloud-platform"},
              {"aud", token_uri},
              {"iat", now},
              {"exp", now + 3600}};
          const std::string signing_input =
              base64UrlString(header.dump()) + "." + base64UrlString(claims.dump());
          const auto signature = rsaSha256Sign(private_key, signing_input);
          if (!signature.has_value()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google service account private_key could not be parsed for RSA signing", false);
          }
          const std::string assertion =
              signing_input + "." + base64UrlString(std::string_view(
                  reinterpret_cast<const char*>(signature->data()), signature->size()));
          token_req.body = "grant_type=" + formUrlEncode("urn:ietf:params:oauth:grant-type:jwt-bearer") +
                           "&assertion=" + formUrlEncode(assertion);
        } else if (type == "authorized_user") {
          const std::string client_id = jsonStrOr(vertex_adc_json, "client_id");
          const std::string client_secret = jsonStrOr(vertex_adc_json, "client_secret");
          const std::string refresh_token = jsonStrOr(vertex_adc_json, "refresh_token");
          if (client_id.empty() || client_secret.empty() || refresh_token.empty()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google authorized_user credentials are missing client_id, client_secret or refresh_token", false);
          }
          token_req.body = "grant_type=refresh_token&client_id=" + formUrlEncode(client_id) +
                           "&client_secret=" + formUrlEncode(client_secret) +
                           "&refresh_token=" + formUrlEncode(refresh_token);
        } else if (type == "external_account") {
          const std::string token_url = jsonStrOr(vertex_adc_json, "token_url");
          const std::string audience = jsonStrOr(vertex_adc_json, "audience");
          const std::string subject_type = jsonStrOr(vertex_adc_json, "subject_token_type");
          if (token_url.empty() || audience.empty() || subject_type.empty() ||
              !vertex_adc_json.contains("credential_source") ||
              !vertex_adc_json["credential_source"].is_object()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google external_account credentials are incomplete", false);
          }
          const auto& source = vertex_adc_json["credential_source"];
          auto extractSubject = [&](const std::string& raw) -> std::string {
            if (vertex_adc_json.contains("format") && vertex_adc_json["format"].is_object() &&
                jsonStrOr(vertex_adc_json["format"], "type") == "json") {
              const auto doc = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
              const std::string field = jsonStrOr(vertex_adc_json["format"], "subject_token_field_name");
              return doc.is_object() && !field.empty() ? jsonStrOr(doc, field.c_str()) : std::string{};
            }
            return trimAsciiCopy(raw);
          };
          std::string subject;
          if (vertex_adc_json["credential_source"].contains("file") &&
              vertex_adc_json["credential_source"]["file"].is_string()) {
            subject = extractSubject(readTextFile(jsonStrOr(source, "file")));
          } else if (source.contains("environment_id") && source["environment_id"].is_string()) {
            auto subject_or = awsExternalAccountSubjectToken(transport_.get(), stop, source, audience, resolveAuthEnv);
            if (!subject_or) return subject_or.error();
            subject = std::move(subject_or.value());
          } else if (source.contains("executable") && source["executable"].is_object()) {
            auto subject_or = googleExternalAccountExecutableSubject(
                vertex_adc_json, source["executable"], audience, subject_type,
                resolveAuthEnv("GOOGLE_EXTERNAL_ACCOUNT_ALLOW_EXECUTABLES") == "1");
            if (!subject_or) return subject_or.error();
            subject = std::move(subject_or.value());
          } else if (source.contains("url") && source["url"].is_string() && transport_) {
            net::HttpRequest source_req;
            source_req.method = "GET";
            source_req.url = jsonStrOr(source, "url");
            if (source.contains("headers") && source["headers"].is_object()) {
              for (auto it = source["headers"].begin(); it != source["headers"].end(); ++it) {
                if (it.value().is_string()) source_req.headers.emplace_back(it.key(), it.value().get<std::string>());
              }
            }
            source_req.connect_timeout_ms = 8'000;
            source_req.idle_timeout_ms = 12'000;
            source_req.allow_redirects = false;
            auto source_res = transport_->sendBuffered(source_req, stop, 512u * 1024u);
            if (!source_res) return source_res.error();
            if (source_res.value().first.status_code < 200 || source_res.value().first.status_code >= 300) {
              return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                                 "Google external_account subject token endpoint answered " +
                                     std::to_string(source_res.value().first.status_code), false);
            }
            subject = extractSubject(source_res.value().second);
          }
          if (subject.empty()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google external_account subject token is unavailable", false);
          }
          token_req.url = token_url;
          token_req.body = "grant_type=" + formUrlEncode("urn:ietf:params:oauth:grant-type:token-exchange") +
                           "&audience=" + formUrlEncode(audience) +
                           "&scope=" + formUrlEncode("https://www.googleapis.com/auth/cloud-platform") +
                           "&requested_token_type=" +
                           formUrlEncode("urn:ietf:params:oauth:token-type:access_token") +
                           "&subject_token_type=" + formUrlEncode(subject_type) +
                           "&subject_token=" + formUrlEncode(subject);
        } else {
          recognized = false;
        }
        if (recognized) {
          if (!transport_) {
            return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                               "Google ADC requires an HTTP transport to exchange credentials", false);
          }
          auto token_res = transport_->sendBuffered(token_req, stop, 512u * 1024u);
          if (!token_res) return token_res.error();
          if (token_res.value().first.status_code < 200 || token_res.value().first.status_code >= 300) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                               "Google token endpoint answered " +
                                   std::to_string(token_res.value().first.status_code), false);
          }
          const auto doc = nlohmann::json::parse(token_res.value().second.begin(),
                                                 token_res.value().second.end(), nullptr, false);
          if (!doc.is_object()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                               "Google token endpoint did not return JSON", false);
          }
          google_adc_token = jsonStrOr(doc, "access_token");
          int64_t expires_in = 3600;
          if (auto it = doc.find("expires_in"); it != doc.end() && it->is_number()) {
            expires_in = static_cast<int64_t>(it->get<double>());
          }
          adc_expires_at = adc_now + expires_in;
          // external_account 若声明 service_account_impersonation_url，再用联邦令牌换取目标服务账号的 access token。
          const std::string impersonation_url = jsonStrOr(vertex_adc_json, "service_account_impersonation_url");
          if (type == "external_account" && !google_adc_token.empty() && !impersonation_url.empty()) {
            net::HttpRequest imp_req;
            imp_req.method = "POST";
            imp_req.url = impersonation_url;
            imp_req.headers.emplace_back("Accept", "application/json");
            imp_req.headers.emplace_back("Content-Type", "application/json");
            imp_req.headers.emplace_back("Authorization", "Bearer " + google_adc_token);
            imp_req.body = nlohmann::json{{"scope", nlohmann::json::array({"https://www.googleapis.com/auth/cloud-platform"})},
                                         {"lifetime", "3600s"}}.dump();
            imp_req.connect_timeout_ms = 8'000;
            imp_req.idle_timeout_ms = 12'000;
            imp_req.allow_redirects = false;
            auto imp_res = transport_->sendBuffered(imp_req, stop, 512u * 1024u);
            if (!imp_res) return imp_res.error();
            if (imp_res.value().first.status_code < 200 || imp_res.value().first.status_code >= 300) {
              return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                                 "Google service account impersonation answered " +
                                     std::to_string(imp_res.value().first.status_code), false);
            }
            const auto imp_doc = nlohmann::json::parse(imp_res.value().second.begin(),
                                                       imp_res.value().second.end(), nullptr, false);
            google_adc_token = imp_doc.is_object() ? jsonStrOr(imp_doc, "accessToken") : std::string{};
            if (imp_doc.is_object()) {
              const std::string expire_time = jsonStrOr(imp_doc, "expireTime");
              if (!expire_time.empty()) parseUtcDateTime(expire_time, adc_expires_at);
            }
          }
          rememberGoogleAccessToken(adc_cache_source, google_adc_token, adc_expires_at);
        }
      }
      }
      // 无 ADC 文件：GCE metadata server 默认服务账号令牌（主机级令牌缓存，语义同 google-auth）。
      std::string gce_metadata_error;
      if (google_adc_token.empty() && !vertex_adc_json.is_object()) {
        const std::string gce_cache_source = "google-gce|" + googleGceMetadataBaseUrl(resolveAuthEnv);
        if (auto cached = lookupGoogleAccessTokenCache(gce_cache_source)) google_adc_token = *cached;
        if (google_adc_token.empty()) {
          int64_t expires_in = 3600;
          auto token_or = googleGceMetadataToken(transport_.get(), stop, resolveAuthEnv, expires_in);
          if (token_or) {
            google_adc_token = std::move(token_or.value());
            rememberGoogleAccessToken(gce_cache_source, google_adc_token, unixNowSeconds() + expires_in);
          } else {
            // 保留 metadata 失败原因，避免非 GCE 机器上只看到笼统的缺少凭据。
            gce_metadata_error = token_or.error().message;
          }
        }
      }
      if (google_adc_token.empty()) {
        return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                           "Google Vertex ADC did not yield an access token; configure GOOGLE_APPLICATION_CREDENTIALS or GOOGLE_OAUTH_ACCESS_TOKEN" +
                               (gce_metadata_error.empty() ? std::string{} : " (GCE metadata: " + gce_metadata_error + ")"),
                           false);
      }
    } else if (catalog_provider != nullptr && catalog_provider->auth == CatalogAuth::AwsBedrock) {
      skip_aws_auth = resolveAuthEnv("AWS_BEDROCK_SKIP_AUTH") == "1";
      // 交互式 api-key 登录写入的 bearer token（records.llm-pi-ai/amazon-bedrock）；pi-ai：credential.key 优先。
      if (resolved_secret.empty() && credentials_) {
        auto rec_key = credentials_->readApiKeyRecord("llm-pi-ai/amazon-bedrock");
        if (!rec_key) return rec_key.error();
        if (rec_key.value().has_value() && !rec_key.value()->empty()) {
          resolved_secret = SecretString(*rec_key.value());
          resolved_env_ref.clear();
          used_oauth_grant = false;
        }
      }
      // Bearer token 优先；它不是 AWS 的 access key 引用名。
      if (!profile_.api_key_env.empty() && profile_.api_key_env != "AWS_ACCESS_KEY_ID" &&
          profile_.api_key_env != "AWS_SECRET_ACCESS_KEY" && profile_.api_key_env != "AWS_SESSION_TOKEN") {
        auto ok = tryResolveOneRef(profile_.api_key_env);
        if (!ok) return ok.error();
      }
      if (resolved_secret.empty()) {
        auto ok = tryResolveOneRef("AWS_BEARER_TOKEN_BEDROCK");
        if (!ok) return ok.error();
      }
      if (resolved_secret.empty() && !skip_aws_auth) {
        // 显式 AWS_PROFILE：解析失败必须报错，不得静默回退到 env AK/SK。
        auto applyResolved = [&](const Result<std::optional<AwsTemporaryCredential>>& resolved) -> Result<bool> {
          if (!resolved) return resolved.error();
          if (!resolved.value().has_value()) return false;
          aws_access_key = resolved.value()->access_key;
          aws_secret_key = resolved.value()->secret_key;
          aws_session_token = resolved.value()->session_token;
          used_aws_sigv4 = true;
          return true;
        };
        const std::string explicit_profile = resolveAuthEnv("AWS_PROFILE");
        if (!explicit_profile.empty()) {
          auto resolved = resolveAwsProfileCredential(explicit_profile, loadAwsProfileByName, resolveAuthEnv,
                                                      transport_.get(), stop);
          auto applied = applyResolved(resolved);
          if (!applied) return applied.error();
          if (!applied.value()) {
            return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                               "AWS profile '" + explicit_profile + "' did not resolve credentials", false);
          }
        }
        if (!used_aws_sigv4) {
          const std::string access_ref = profile_.api_key_env == "AWS_ACCESS_KEY_ID" ? profile_.api_key_env : "AWS_ACCESS_KEY_ID";
          auto a = tryResolveRefValue(access_ref, aws_access_key);
          if (!a) return a.error();
          auto s = tryResolveRefValue("AWS_SECRET_ACCESS_KEY", aws_secret_key);
          if (!s) return s.error();
          auto t = tryResolveRefValue("AWS_SESSION_TOKEN", aws_session_token);
          if (!t) return t.error();
          used_aws_sigv4 = a.value() && s.value();
          if (!used_aws_sigv4) {
            aws_access_key.clear();
            aws_secret_key.clear();
            aws_session_token.clear();
            // 无 AWS_PROFILE 时 default profile 是可选的：未配置则继续 ECS/WebIdentity。
            if (loadAwsProfileByName("default").found) {
              auto resolved = resolveAwsProfileCredential("default", loadAwsProfileByName, resolveAuthEnv,
                                                          transport_.get(), stop);
              auto applied = applyResolved(resolved);
              if (!applied) return applied.error();
            }
          }
        }
      }
      // ECS 任务角色：从容器凭据端点取临时 AK/SK/SessionToken。
      if (!used_aws_sigv4 && resolved_secret.empty() && transport_) {
        auto ecs = fetchAwsEcsContainerCredential(*transport_, stop, resolveAuthEnv);
        if (!ecs) return ecs.error();
        if (ecs.value().has_value()) {
          aws_access_key = ecs.value()->access_key;
          aws_secret_key = ecs.value()->secret_key;
          aws_session_token = ecs.value()->session_token;
          used_aws_sigv4 = true;
        }
      }
      // WebIdentity：用 token 文件向 STS 换取临时 AK/SK/SessionToken。
      if (!used_aws_sigv4 && resolved_secret.empty() && transport_) {
        const std::string token_file = resolveAuthEnv("AWS_WEB_IDENTITY_TOKEN_FILE");
        const std::string role_arn = resolveAuthEnv("AWS_ROLE_ARN");
        if (!token_file.empty() && !role_arn.empty()) {
          std::string region = resolveAuthEnv("AWS_REGION");
          if (region.empty()) region = resolveAuthEnv("AWS_DEFAULT_REGION");
          if (region.empty()) region = loadAwsProfile().region;
          if (region.empty()) region = "us-east-1";
          std::string session_name = resolveAuthEnv("AWS_ROLE_SESSION_NAME");
          if (session_name.empty()) session_name = "dsh-session";
          const std::string cache_key = "web-identity|" + region + "|" + role_arn + "|" +
                                      session_name + "|" + token_file;
          if (auto hit = lookupAwsCredentialCache(cache_key)) {
            aws_access_key = hit->access_key;
            aws_secret_key = hit->secret_key;
            aws_session_token = hit->session_token;
            used_aws_sigv4 = true;
          } else {
            const std::string token = trimAsciiCopy(readTextFile(token_file));
            if (!token.empty()) {
            std::string form = "Action=AssumeRoleWithWebIdentity&Version=2011-06-15&RoleArn=" +
                               formUrlEncode(role_arn) + "&RoleSessionName=" + formUrlEncode(session_name) +
                               "&WebIdentityToken=" + formUrlEncode(token);
            net::HttpRequest req;
            req.method = "POST";
            req.url = awsStsEndpoint(region);
            req.headers.emplace_back("Accept", "application/xml");
            req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
            req.body = std::move(form);
            req.connect_timeout_ms = 8'000;
            req.idle_timeout_ms = 12'000;
            req.allow_redirects = false;
            auto res = transport_->sendBuffered(req, stop, 512u * 1024u);
            if (!res) return res.error();
            const int status = res.value().first.status_code;
            if (status < 200 || status >= 300) {
              return Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                                 "STS AssumeRoleWithWebIdentity answered " + std::to_string(status), false);
            }
            const std::string body = res.value().second;
            AwsTemporaryCredential temp;
            temp.access_key = xmlTagText(body, "AccessKeyId");
            temp.secret_key = xmlTagText(body, "SecretAccessKey");
            temp.session_token = xmlTagText(body, "SessionToken");
            parseUtcDateTime(xmlTagText(body, "Expiration"), temp.expires_at);
            if (temp.access_key.empty() || temp.secret_key.empty()) {
              return Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                                 "STS AssumeRoleWithWebIdentity returned no usable credentials", false);
            }
            rememberAwsCredential(cache_key, temp);
            aws_access_key = temp.access_key;
            aws_secret_key = temp.secret_key;
            aws_session_token = temp.session_token;
            used_aws_sigv4 = true;
          }
          }
        }
      }
    } else if (auth_order_ == DeepSeekAuthOrder::PreferAccountThenApiKey) {
      auto acc_ok = tryResolveAccount();
      if (!acc_ok) return acc_ok.error();
      if (!acc_ok.value()) {
        auto key_ok = tryResolveApiKey();
        if (!key_ok) return key_ok.error();
      }
    } else {
      auto key_ok = tryResolveApiKey();
      if (!key_ok) return key_ok.error();
      if (!key_ok.value() && auth_order_ == DeepSeekAuthOrder::PreferApiKeyThenAccount) {
        auto acc_ok = tryResolveAccount();
        if (!acc_ok) return acc_ok.error();
      }
    }

    // 仅非目录的自定义端点且未命名任何凭据时允许无密钥直连（如本地 Ollama/vLLM）；目录 provider 必须真实解析到凭据。
    const bool allow_keyless_custom =
        catalog_provider == nullptr &&
        profile_.provider_id != "deepseek-official" &&
        profile_.provider_id != "deepseek-account" &&
        !is_gemini_proto &&
        profile_.api_key_env.empty() &&
        !profile_.base_url.empty();

    if (resolved_secret.empty() && !used_aws_sigv4 && !used_google_adc && !skip_aws_auth && !allow_keyless_custom) {
      if (catalog_provider != nullptr && catalog_provider->credential_envs.empty()) {
        return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                           "Provider '" + profile_.provider_id +
                               "' authenticates through OAuth sign-in, which this build does not implement yet");
      }
      std::string fallback_list;
      if (catalog_provider != nullptr) {
        for (const auto& ref : catalog_provider->credential_envs) {
          if (!fallback_list.empty()) fallback_list += ", ";
          fallback_list += ref;
        }
      }
      const std::string hint =
          allow_account_here
              ? "Sign in with DeepSeek account or configure '" + profile_.api_key_env + "'"
              : "No API key configured for credential ref '" + profile_.api_key_env + "'" +
                    (fallback_list.empty() ? std::string{} : " (env fallbacks: " + fallback_list + ")");
      return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL", hint);
    }

    // rc.4：不在内置目录里的路由必须显式声明 api；兼容层缺省填充的 openai-completions（api_explicit=false）不是真实的显式声明。
    // DeepSeek 官方/账号路由是 DSH-N 代码固定 protocol 的程序化路由，不受此约束；放在凭据解析之后以保留既有鉴权错误优先级。
    if (catalog_provider == nullptr && !profile_.api_explicit && !is_deepseek_messages &&
        profile_.provider_id != "deepseek-official" && profile_.provider_id != "deepseek-account") {
      return Error::make(ErrorDomain::Llm, "MISSING_PROTOCOL",
                         "Provider '" + profile_.provider_id +
                             "' is not a built-in catalog route and does not declare an explicit api protocol",
                         false);
    }
    std::string codex_account_id;
    if (is_codex_proto && !resolved_secret.empty()) {
      // Codex OAuth 访问令牌是 JWT，chatgpt_account_id 取自固定 claim；也允许用环境变量覆盖非 JWT 令牌。
      const std::string token(resolved_secret.expose());
      const size_t d1 = token.find('.');
      const size_t d2 = d1 == std::string::npos ? std::string::npos : token.find('.', d1 + 1);
      if (d1 != std::string::npos && d2 != std::string::npos) {
        std::string payload = token.substr(d1 + 1, d2 - d1 - 1);
        for (char& c : payload) {
          if (c == '-') c = '+';
          else if (c == '_') c = '/';
        }
        while (payload.size() % 4 != 0) payload.push_back('=');
        if (auto decoded = crypto::fromBase64(payload); decoded.has_value()) {
          const auto claims = nlohmann::json::parse(decoded->begin(), decoded->end(), nullptr, false);
          if (claims.is_object() && claims.contains("https://api.openai.com/auth") &&
              claims["https://api.openai.com/auth"].is_object()) {
            codex_account_id = jsonStrOr(claims["https://api.openai.com/auth"], "chatgpt_account_id");
          }
        }
      }
      if (codex_account_id.empty()) codex_account_id = resolveAuthEnv("OPENAI_CODEX_ACCOUNT_ID");
      if (codex_account_id.empty()) {
        return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                           "Provider 'openai-codex' could not read chatgpt_account_id from OPENAI_CODEX_ACCESS_TOKEN; "
                           "set OPENAI_CODEX_ACCOUNT_ID when using a non-JWT access token", false);
      }
    }
    std::vector<std::pair<std::string, std::string>> auth_headers;
    bool anthropic_oauth_beta = false;
    if (!resolved_secret.empty()) {
      if (used_account_token) {
        auth_headers.emplace_back(std::string(account::kAccountTokenHeader),
                                  std::string(resolved_secret.expose()));
        // 使用 DSH 账号令牌发出的请求统一携带客户端平台与版本标识头
        for (auto& kv : account::clientIdentityHeaders(true)) {
          auth_headers.push_back(std::move(kv));
        }
      } else {
        const std::string secret(resolved_secret.expose());
        const CatalogAuth auth_kind = catalog_provider != nullptr ? catalog_provider->auth : CatalogAuth::ByProtocol;
        if (profile_.provider_id == "github-copilot") {
          // pi-ai anthropic-messages.js：github-copilot 固定 Bearer（Copilot token），无论协议都不发 x-api-key
          auth_headers.emplace_back("Authorization", "Bearer " + secret);
        } else if (auth_kind == CatalogAuth::CloudflareGateway) {
          // Cloudflare AI Gateway：凭据走 cf-aig-authorization，上游/下游认证头被显式清空
          auth_headers.emplace_back("cf-aig-authorization", "Bearer " + secret);
        } else if (auth_kind == CatalogAuth::Azure) {
          if (is_azure_responses) auth_headers.emplace_back("api-key", secret);
          else auth_headers.emplace_back("Authorization", "Bearer " + secret);
        } else if (auth_kind == CatalogAuth::AnthropicTokenAware) {
          // pi-ai anthropic resolver：ANTHROPIC_AUTH_TOKEN 与 ANTHROPIC_OAUTH_TOKEN 是 Bearer 令牌；ANTHROPIC_API_KEY 才走 x-api-key。
          // OAuth 登录得到的令牌（sk-ant-oat…）同样是 Bearer，并带 Claude Code 身份头与 oauth beta。
          const bool anthropic_oauth = used_oauth_grant || secret.find("sk-ant-oat") != std::string::npos;
          if (resolved_env_ref == "ANTHROPIC_AUTH_TOKEN" || resolved_env_ref == "ANTHROPIC_OAUTH_TOKEN" ||
              anthropic_oauth) {
            auth_headers.emplace_back("Authorization", "Bearer " + secret);
            if (anthropic_oauth) {
              auth_headers.emplace_back("x-app", "cli");
              anthropic_oauth_beta = true;
            }
          } else {
            auth_headers.emplace_back("x-api-key", secret);
          }
        } else if (wire_protocol == "anthropic-messages" &&
                   (used_oauth_grant || secret.find("sk-ant-oat") != std::string::npos)) {
          // 任意 anthropic-messages 路由（含自定义路由）的 OAuth 令牌：对齐 pi-ai createClient → Bearer + Claude Code 身份头
          auth_headers.emplace_back("Authorization", "Bearer " + secret);
          auth_headers.emplace_back("x-app", "cli");
          anthropic_oauth_beta = true;
        } else if (wire_protocol == "anthropic-messages" || wire_protocol == "deepseek-messages") {
          // 对齐原版 llm-deepseek-api-key：DeepSeek Messages API Key 模式与 Anthropic 统一走 x-api-key，保证 files-v3.json scope 跨端共享
          auth_headers.emplace_back("x-api-key", secret);
        } else if (is_gemini_proto || auth_kind == CatalogAuth::GoogleCloud) {
          auth_headers.emplace_back("x-goog-api-key", secret);
        } else {
          auth_headers.emplace_back("Authorization", "Bearer " + secret);
        }
      }
    } else if (used_google_adc && !google_adc_token.empty()) {
      auth_headers.emplace_back("Authorization", "Bearer " + google_adc_token);
    }

    if (is_deepseek_messages && is_official_ds && cur_cat != nullptr &&
        !profile_.models_overridden && on_catalog_updated_) {
      cur_cat->revalidateInBackgroundIfStale(profile_.base_url, auth_headers, on_catalog_updated_);
    }

    // 按路由策略读取并归一化未展开的附件图像（DeepSeek 沿用 v41 网格策略，非 DeepSeek 默认单边上限 2000px）
    std::unordered_map<std::string, NormalizedImageVariant> normalized_variants;
    if (cur_att != nullptr) {
      ImageNormalizePolicy non_deepseek_policy;
      if (!is_deepseek_messages) {
        const int max_dim =
            (profile_.request_image_max_dimension > 0) ? profile_.request_image_max_dimension : 2000;
        non_deepseek_policy.cache_namespace = "std";
        non_deepseek_policy.max_grid_tokens = 0;
        non_deepseek_policy.max_width = max_dim;
        non_deepseek_policy.max_height = max_dim;
        non_deepseek_policy.max_pixels = 2048LL * 2048;
        // 整次请求 Base64 总预算 20 MiB 均摊 20 张图，按 Base64 4/3 膨胀换算单图原始字节上限（786,432 字节）
        constexpr int64_t kPiAiDefaultMaxRawImageBytes = (20LL * 1024 * 1024 / 20 / 4) * 3;
        non_deepseek_policy.max_bytes = kPiAiDefaultMaxRawImageBytes;
      }
      for (auto& msg : effective_req.messages) {
        for (auto& blk : msg.content) {
          if (blk.type != ContentBlock::Type::Image || blk.image_offloaded ||
              !blk.text.empty() || blk.image_hash.empty()) {
            continue;
          }
          const std::string att_id = canonicalAttachmentId(blk.image_hash);
          auto it = normalized_variants.find(att_id);
          if (it == normalized_variants.end()) {
            auto raw_res = cur_att->getBytes(bareSha256Hex(blk.image_hash));
            if (!raw_res) return raw_res.error();
            auto norm_res =
                is_deepseek_messages
                    ? normalizeDeepSeekRequestImage(blk.image_hash, raw_res.value(), cur_home)
                    : normalizeRequestImage(blk.image_hash, raw_res.value(), non_deepseek_policy, cur_home);
            if (!norm_res) return norm_res.error();
            it = normalized_variants.emplace(att_id, std::move(norm_res.value())).first;
          }
          if (!is_deepseek_messages) {
            blk.image_media_type = it->second.media_type;
            blk.text = crypto::toBase64(it->second.bytes);
          }
        }
      }
    }

    auto populateInlineBase64FromVariants = [&]() {
      for (auto& msg : effective_req.messages) {
        for (auto& blk : msg.content) {
          if (blk.type != ContentBlock::Type::Image || blk.image_offloaded || !blk.text.empty() ||
              blk.image_hash.empty()) {
            continue;
          }
          auto it = normalized_variants.find(canonicalAttachmentId(blk.image_hash));
          if (it != normalized_variants.end()) {
            blk.image_media_type = it->second.media_type;
            blk.text = crypto::toBase64(it->second.bytes);
          }
        }
      }
    };

    std::vector<std::pair<std::string, std::string>> used_variant_file_pairs;
    net::HttpRequest http_req;

    auto buildAttemptHttpRequest = [&](bool force_inline_images) -> Result<void> {
      used_variant_file_pairs.clear();
      nlohmann::json body_json;
      std::vector<std::string> beta_flags;

      if (is_deepseek_messages) {
        std::unordered_map<std::string, std::string> file_ids;
        bool use_files_api = (!force_inline_images && cur_files != nullptr && !normalized_variants.empty());
        if (use_files_api) {
          for (const auto& [att_id, variant] : normalized_variants) {
            auto up_res = cur_files->ensureUploaded(variant, profile_.base_url, auth_headers, stop);
            if (!up_res) {
              if (stop.stop_requested()) {
                return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM image upload cancelled");
              }
              DSH_LOG_WARN("llm", "Files API upload failed (" + up_res.error().message +
                                      "), falling back to inline Base64 for request");
              use_files_api = false;
              file_ids.clear();
              used_variant_file_pairs.clear();
              break;
            }
            file_ids.emplace(att_id, up_res.value().file_id);
            used_variant_file_pairs.emplace_back(variant.variant_id, up_res.value().file_id);
          }
        }
        if (!use_files_api && !normalized_variants.empty()) {
          populateInlineBase64FromVariants();
        }
        bool has_tool_changes = false;
        detail::MessagesWireOptions msg_opts;
        msg_opts.is_deepseek_protocol = true;
        msg_opts.include_session_log = is_official_ds;
        msg_opts.reasoning = reasoning_spec;
        if (mdef != nullptr) {
          msg_opts.system_prompt_update = mdef->system_prompt_update;
          msg_opts.tool_update = mdef->tool_update;
        }
        if (msg_opts.system_prompt_update.empty() && effective_req.selection.model == "deepseek-flash") {
          msg_opts.system_prompt_update = "in-history";
        }
        if (msg_opts.tool_update.empty() && effective_req.selection.model == "deepseek-flash") {
          msg_opts.tool_update = "addition-only";
        }
        body_json = detail::serializeDeepSeekMessagesBodyEx(
            effective_req,
            (use_files_api && !file_ids.empty()) ? &file_ids : nullptr,
            msg_opts,
            &has_tool_changes);
        if (use_files_api && !file_ids.empty()) {
          beta_flags.emplace_back("files-api-2025-04-14");
        }
        if (has_tool_changes) {
          beta_flags.emplace_back("mid-conversation-tool-changes-2026-07-01");
        }
      } else if (wire_protocol == "anthropic-messages") {
        body_json = detail::serializeAnthropicMessagesBodyEx(
            effective_req, reasoning_spec, profile_.cache_retention != "none", anthropic_oauth_beta);
        if (anthropic_oauth_beta) {
          // OAuth 令牌必须携带 Claude Code 的 oauth beta（对齐 pi-ai getBetaFeatures）
          beta_flags.emplace_back("claude-code-20250219");
          beta_flags.emplace_back("oauth-2025-04-20");
          // 且系统提示首位固定为 Claude Code 身份块（pi-ai：For OAuth tokens, we MUST include Claude Code identity）
          nlohmann::json identity_block = {
              {"type", "text"},
              {"text", "You are Claude Code, Anthropic's official CLI tool for Claude."}};
          if (body_json.contains("system") && body_json["system"].is_array()) {
            body_json["system"].insert(body_json["system"].begin(), std::move(identity_block));
          } else if (body_json.contains("system") && body_json["system"].is_string()) {
            nlohmann::json blocks = nlohmann::json::array();
            blocks.push_back(std::move(identity_block));
            blocks.push_back({{"type", "text"}, {"text", body_json["system"].get<std::string>()}});
            body_json["system"] = std::move(blocks);
          } else {
            body_json["system"] = nlohmann::json::array({std::move(identity_block)});
          }
        }
      } else if (is_gemini_proto || is_vertex_proto) {
        body_json = detail::serializeGeminiBodyEx(effective_req, reasoning_spec);
      } else if (is_responses_proto) {
        ProviderRegistry::OpenAiWireOptions resp_opts;
        resp_opts.prompt_cache_key_mode = !profile_.compat.prompt_cache_key_mode.empty()
                                              ? profile_.compat.prompt_cache_key_mode
                                              : (catalog_model != nullptr ? catalog_model->prompt_cache_key_mode : std::string{});
        body_json = detail::serializeOpenAiResponsesBodyEx(effective_req, reasoning_spec, resp_opts);
      } else if (is_codex_proto) {
        body_json = detail::serializeCodexBodyEx(effective_req, reasoning_spec);
      } else if (is_mistral_proto) {
        body_json = detail::serializeMistralBodyEx(effective_req, reasoning_spec);
      } else if (is_pi_messages_proto) {
        body_json = detail::serializePiMessagesBodyEx(effective_req, reasoning_spec, profile_.cache_retention);
      } else if (is_interactions_proto) {
        body_json = detail::serializeGoogleInteractionsBodyEx(effective_req, reasoning_spec);
      } else if (is_bedrock_proto) {
        body_json = detail::serializeBedrockBodyEx(
            effective_req, reasoning_spec, profile_.thinking_budgets, effective_req.selection.model,
            catalog_model != nullptr ? catalog_model->name : std::string{}, profile_.cache_retention);
      } else {
        const bool is_openai_direct = (endpoint.find("api.openai.com") != std::string::npos);
        const bool is_openrouter = (endpoint.find("openrouter.ai") != std::string::npos);
        ProviderRegistry::OpenAiWireOptions wire_opts;
        wire_opts.thinking_format = effective_thinking_format;
        wire_opts.use_max_completion_tokens =
            is_openai_direct || (endpoint.find("openai.azure.com") != std::string::npos);
        wire_opts.supports_reasoning_content = !is_openai_direct;
        wire_opts.prompt_cache_key_mode = !profile_.compat.prompt_cache_key_mode.empty()
                                              ? profile_.compat.prompt_cache_key_mode
                                              : (catalog_model != nullptr ? catalog_model->prompt_cache_key_mode : std::string{});
        wire_opts.requires_non_null_assistant_content =
            profile_.compat.requires_non_null_assistant_content.value_or(
                catalog_model != nullptr && catalog_model->requires_non_null_assistant_content);
        wire_opts.requires_tools_with_tool_history =
            profile_.compat.requires_tools_with_tool_history.value_or(
                catalog_model != nullptr && catalog_model->requires_tools_with_tool_history);

        body_json = detail::serializeOpenAiCompletionsBodyEx(effective_req, reasoning_spec, wire_opts);
        const bool send_cache_key =
            (wire_opts.prompt_cache_key_mode == "enabled") ||
            (wire_opts.prompt_cache_key_mode != "disabled" && is_openai_direct);
        if (send_cache_key && !effective_req.deepseek_ext.session_id.empty()) {
          std::string cache_key = effective_req.deepseek_ext.session_id;
          if (cache_key.size() > 64) cache_key.resize(64);
          body_json["prompt_cache_key"] = std::move(cache_key);
        }
        // 对齐原版 pi-ai：OpenRouter 路由下的 Anthropic 模型自动附加三段 cache_control 断点
        if (is_openrouter && effective_req.selection.model.starts_with("anthropic/") &&
            profile_.cache_retention != "none") {
          detail::applyOpenRouterAnthropicCacheControl(body_json);
        }
      }

      // Azure：请求体 model 发送部署名（AZURE_OPENAI_DEPLOYMENT_NAME_MAP 可按模型 id 覆盖，默认同名）。
      if (is_azure_provider && body_json.is_object()) {
        std::string deployment = effective_req.selection.model;
        const std::string map = resolveEnvVar("AZURE_OPENAI_DEPLOYMENT_NAME_MAP");
        size_t start = 0;
        while (!map.empty() && start <= map.size()) {
          const size_t comma = map.find(',', start);
          const std::string entry = trimAsciiCopy(map.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
          const size_t eq = entry.find('=');
          if (eq != std::string::npos && trimAsciiCopy(entry.substr(0, eq)) == effective_req.selection.model) {
            const std::string mapped = trimAsciiCopy(entry.substr(eq + 1));
            if (!mapped.empty()) deployment = mapped;
            break;
          }
          if (comma == std::string::npos) break;
          start = comma + 1;
        }
        body_json["model"] = deployment;
      }

      // rc.4 supportsLongCacheRetention：目录模型用 pi-ai 1.9.0 快照值；自定义路由按 openai-completions 的主机探测规则保守判定。
      bool supports_long_cache_retention = true;
      if (catalog_model != nullptr) {
        supports_long_cache_retention = catalog_model->supports_long_cache_retention;
      } else if (wire_protocol == "openai-completions") {
        auto has = [](std::string_view haystack, std::string_view needle) {
          return haystack.find(needle) != std::string_view::npos;
        };
        const std::string& pid_ = profile_.provider_id;
        const bool blocked = pid_ == "together" || pid_ == "cloudflare-workers-ai" || pid_ == "cloudflare-ai-gateway" ||
                             pid_ == "nvidia" || pid_ == "ant-ling" || has(route_base_url, "api.together.") ||
                             has(route_base_url, "api.cloudflare.com") || has(route_base_url, "gateway.ai.cloudflare.com") ||
                             has(route_base_url, "integrate.api.nvidia.com") || has(route_base_url, "api.ant-ling.com");
        supports_long_cache_retention = !blocked;
      }
      const bool cache_long_requested = (profile_.cache_retention == "long");
      if (cache_long_requested && !supports_long_cache_retention) {
        warnOnce("cache-long-" + profile_.provider_id,
                 "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                     ": cacheRetention=long is not supported by this model (supportsLongCacheRetention=false); using short retention");
      }
      if (!profile_.cache_retention.empty() && (wire_protocol == "google-generative-ai" || is_vertex_proto)) {
        warnOnce("cache-google-" + profile_.provider_id,
                 "Provider=" + profile_.provider_id +
                     ": cacheRetention is not applicable to google-generative-ai (pi-ai 1.9.0) and has no effect");
      }
      // rc.4 cacheRetention 消费：none 抑制缓存字段；long 仅在模型支持时下发 24h 保留；Anthropic 路由按显式 short/long 附加 cache_control 断点。
      if (profile_.cache_retention == "none" && body_json.is_object()) {
        body_json.erase("prompt_cache_key");
        body_json.erase("prompt_cache_retention");
        if (wire_protocol == "anthropic-messages") eraseAnthropicCacheControl(body_json);
      } else if (cache_long_requested && supports_long_cache_retention &&
                 (is_responses_proto || wire_protocol == "openai-completions")) {
        body_json["prompt_cache_retention"] = "24h";
      }
      if (wire_protocol == "anthropic-messages" &&
          (profile_.cache_retention == "short" || profile_.cache_retention == "long") && body_json.is_object()) {
        nlohmann::json cache_control = {{"type", "ephemeral"}};
        if (profile_.cache_retention == "long" && supports_long_cache_retention) cache_control["ttl"] = "1h";
        auto attachToLastBlock = [&](nlohmann::json& owner) {
          if (owner.is_object()) {
            owner["cache_control"] = cache_control;
          } else if (owner.is_array() && !owner.empty() && owner.back().is_object()) {
            owner.back()["cache_control"] = cache_control;
          }
        };
        if (body_json.contains("system")) {
          auto& sys = body_json["system"];
          if (sys.is_string()) {
            const std::string text = sys.get<std::string>();
            if (!text.empty()) {
              sys = nlohmann::json::array({{{"type", "text"}, {"text", text}, {"cache_control", cache_control}}});
            }
          } else {
            attachToLastBlock(sys);
          }
        }
        if (body_json.contains("tools")) attachToLastBlock(body_json["tools"]);
        if (body_json.contains("messages") && body_json["messages"].is_array() && !body_json["messages"].empty()) {
          auto& last_msg = body_json["messages"].back();
          const std::string role = last_msg.is_object() ? jsonStrOr(last_msg, "role") : std::string{};
          // 对齐 pi-ai：只给末尾 user/system 消息挂缓存断点；assistant 消息（预填/工具回合）不挂。
          if ((role == "user" || role == "system") && last_msg.contains("content")) {
            auto& content = last_msg["content"];
            if (content.is_string()) {
              const std::string text = content.get<std::string>();
              if (!text.empty()) {
                content = nlohmann::json::array({{{"type", "text"}, {"text", text}, {"cache_control", cache_control}}});
              }
            } else if (content.is_array() && !content.empty() && content.back().is_object()) {
              const std::string btype = jsonStrOr(content.back(), "type");
              if (btype == "text" || btype == "image" || btype == "tool_result" ||
                  btype == "tool_addition" || btype == "tool_removal") {
                content.back()["cache_control"] = cache_control;
              }
            }
          }
        }
      }
      // rc.4 thinkingBudgets：Anthropic 覆盖 thinking.budget_tokens；Gemini 预算型模型写入 thinkingBudget；其余协议给出显式诊断。
      if (!profile_.thinking_budgets.empty() && body_json.is_object()) {
        const std::optional<int64_t> budget = pickThinkingBudget(profile_.thinking_budgets, reasoning_spec.canonical_effort);
        if (wire_protocol == "anthropic-messages") {
          if (budget.has_value() && *budget > 0 && body_json.contains("thinking") && body_json["thinking"].is_object() &&
              jsonStrOr(body_json["thinking"], "type") == "enabled") {
            const int64_t room = std::max<int64_t>(1024, static_cast<int64_t>(effective_req.selection.max_tokens) - 1024);
            body_json["thinking"]["budget_tokens"] = std::min(*budget, room);
          }
        } else if (wire_protocol == "google-generative-ai" || is_vertex_proto) {
          if (body_json.contains("generationConfig") && body_json["generationConfig"].is_object() &&
              body_json["generationConfig"].contains("thinkingConfig") &&
              body_json["generationConfig"]["thinkingConfig"].is_object()) {
            auto& tc = body_json["generationConfig"]["thinkingConfig"];
            if (usesGeminiThinkingLevel(effective_req.selection.model)) {
              warnOnce("budget-level-" + profile_.provider_id + "-" + effective_req.selection.model,
                       "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                           ": thinkingBudgets is ignored for Gemini thinking-level models (pi-ai only honors it for thinkingBudget models)");
            } else if (budget.has_value() && *budget > 0 && tc.contains("thinkingLevel")) {
              // 预算型 Gemini：pi-ai 用 thinkingBudget 而非 thinkingLevel；用显式档位预算替换 DSH-N 原本下发的 thinkingLevel。
              tc.erase("thinkingLevel");
              tc["thinkingBudget"] = *budget;
            }
          }
        } else if (is_bedrock_proto) {
          // Bedrock 的 budget 已在 serializeBedrockBodyEx 内消费。
        } else {
          warnOnce("budget-proto-" + profile_.provider_id + "-" + wire_protocol,
                   "Provider=" + profile_.provider_id + ": thinkingBudgets is not wired for protocol '" + wire_protocol +
                       "' in this build; the configured budgets are ignored");
        }
      }

      http_req = net::HttpRequest{};
      http_req.method = "POST";
      http_req.url = endpoint;
      http_req.body = body_json.dump();
      http_req.idle_timeout_ms = effective_req.idle_timeout_ms;
      // rc.4 timeoutMs 是整次请求超时预算（pi-ai options.timeoutMs），映射到传输层总超时。
      if (profile_.timeout_ms.has_value() && *profile_.timeout_ms > 0) {
        http_req.total_timeout_ms = *profile_.timeout_ms;
      }
      http_req.allow_redirects = false;
      // 对齐原版 attributionHeaders()：所有 LLM 请求统一发送产品 User-Agent
      http_req.headers.emplace_back("User-Agent", net::defaultUserAgent());
      http_req.headers.emplace_back("Content-Type", "application/json");
      http_req.headers.emplace_back("Accept", "text/event-stream");
      if (is_bedrock_proto) upsertHeader(http_req.headers, "Accept", "application/vnd.amazon.eventstream");
      if (is_codex_proto) http_req.headers.emplace_back("originator", "pi");
      // pi-ai 目录模型自带的请求头（Copilot 客户端标识、NVIDIA NVCF 等）；协议/认证保留头稍后由认证与协议层覆盖。
      if (catalog_model != nullptr) {
        for (const auto& [hk, hv] : catalog_model->headers) {
          if (detail::eqAsciiIgnoreCase(hk, "Content-Type") || detail::eqAsciiIgnoreCase(hk, "Accept") ||
              detail::eqAsciiIgnoreCase(hk, "Authorization") || detail::eqAsciiIgnoreCase(hk, "x-api-key") ||
              detail::eqAsciiIgnoreCase(hk, "api-key")) {
            continue;
          }
          upsertHeader(http_req.headers, hk, hv);
        }
      }
      // rc.4 路由自定义请求头（llm-pi-ai.providers.<id>.headers）：排在模型自带头之后、认证头之前。
      for (const auto& [hk, hv] : profile_.headers) {
        if (hk.empty() || hv.empty()) continue;
        if (detail::eqAsciiIgnoreCase(hk, "Content-Length") || detail::eqAsciiIgnoreCase(hk, "Host") ||
            detail::eqAsciiIgnoreCase(hk, "Transfer-Encoding") || detail::eqAsciiIgnoreCase(hk, "Connection")) {
          continue;
        }
        upsertHeader(http_req.headers, hk, hv);
      }
      for (const auto& [hk, hv] : auth_headers) {
        upsertHeader(http_req.headers, hk, hv);
      }
      // Harness attribution wins：User-Agent 始终为产品标识（覆盖目录模型自带的 Copilot User-Agent）。
      upsertHeader(http_req.headers, "User-Agent", net::defaultUserAgent());
      // 协议自动头一律 upsert：与 route headers / 模型 headers 同名时替换而不是重复（rc.4 不发送重复头）。
      if (!effective_req.deepseek_ext.session_id.empty()) {
        const bool is_openrouter = (endpoint.find("openrouter.ai") != std::string::npos);
        if (is_openrouter) {
          upsertHeader(http_req.headers, "x-session-id", effective_req.deepseek_ext.session_id);
        } else if (is_responses_proto) {
          upsertHeader(http_req.headers, "session_id", effective_req.deepseek_ext.session_id);
          upsertHeader(http_req.headers, "x-client-request-id", effective_req.deepseek_ext.session_id);
        }
      }
      if (is_codex_proto) {
        upsertHeader(http_req.headers, "OpenAI-Beta", "responses=experimental");
        upsertHeader(http_req.headers, "chatgpt-account-id", codex_account_id);
        if (!effective_req.deepseek_ext.session_id.empty()) {
          upsertHeader(http_req.headers, "session-id", effective_req.deepseek_ext.session_id);
          upsertHeader(http_req.headers, "x-client-request-id", effective_req.deepseek_ext.session_id);
        }
      }
      if (is_mistral_proto && !effective_req.deepseek_ext.session_id.empty() &&
          profile_.cache_retention != "none") {
        bool has_affinity = false;
        for (const auto& [hk, hv] : http_req.headers) {
          if (detail::eqAsciiIgnoreCase(hk, "x-affinity")) { has_affinity = true; break; }
        }
        if (!has_affinity) upsertHeader(http_req.headers, "x-affinity", effective_req.deepseek_ext.session_id);
      }
      if (is_messages_proto) {
        upsertHeader(http_req.headers, "anthropic-version", "2023-06-01");
      }
      if (!beta_flags.empty()) {
        std::string joined;
        for (size_t i = 0; i < beta_flags.size(); ++i) {
          if (i > 0) joined.push_back(',');
          joined.append(beta_flags[i]);
        }
        upsertHeader(http_req.headers, "anthropic-beta", std::move(joined));
      }
      if (is_deepseek_messages && is_official_ds) {
        if (!effective_req.deepseek_ext.user_id.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-user-id", effective_req.deepseek_ext.user_id);
        }
        if (!effective_req.deepseek_ext.session_id.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-session-id", effective_req.deepseek_ext.session_id);
        }
        if (!effective_req.deepseek_ext.session_type.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-session-type", effective_req.deepseek_ext.session_type);
        }
        if (!effective_req.deepseek_ext.parent_session_id.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-subagent-parent-session-id",
                       effective_req.deepseek_ext.parent_session_id);
        }
        if (effective_req.deepseek_ext.is_compact) {
          upsertHeader(http_req.headers, "x-deepseek-harness-compact", "1");
        }
      }
      if (used_aws_sigv4) {
        detail::signAwsBedrockRequest(http_req, aws_access_key, aws_secret_key, aws_session_token, bedrock_region);
      }
      return Result<void>::success();
    };

    if (auto prep = buildAttemptHttpRequest(false); !prep) {
      return prep.error();
    }

    int64_t delay_ms = retry_.base_delay_ms;
    const bool unbounded = (retry_.mode == "always");
    bool stale_file_retried = false;
    bool delivery_accepted_notified = false;

    for (int attempt = 0; unbounded || attempt <= retry_.max_retries; ++attempt) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM request cancelled");
      }

      std::string error_body;
      bool emitted_any = false;
      bool saw_finish = false;
      bool saw_message_stop = false;
      bool saw_done_marker = false;
      std::string last_finish_reason;
      struct TrackedToolCall {
        std::string name;
        std::string arguments;
      };
      std::unordered_map<int, TrackedToolCall> tracked_tool_calls;
      int text_idx = -1, reason_idx = -1, next_idx = 0;
      std::unordered_map<int, int> tool_map;
      TokenUsage messages_usage;
      OpenAiResponsesSseState responses_state;
      GeminiSseState gemini_state;
      detail::MistralSseState mistral_state;
      detail::PiMessagesSseState pi_messages_state;
      detail::GoogleInteractionsSseState interactions_state;
      detail::BedrockSseState bedrock_state;
      std::optional<Error> sse_error;

      // 仅在收到可见内容或工具调用增量时置位 emitted_any，避免 ping / message_start / error 误判
      ChunkCallback tracked_on_chunk = [&](const StreamChunk& c) {
        StreamChunk mapped;
        const StreamChunk* out = &c;
        if (anthropic_oauth_beta && wire_protocol == "anthropic-messages" &&
            c.kind == StreamChunk::Kind::ToolCallStart && !c.tool_name.empty()) {
          // pi-ai fromClaudeCodeName：Claude Code 规范大小写（Bash/Read/…）反映射回本次请求声明的工具名（大小写无关匹配）
          mapped = c;
          for (const auto& tool : effective_req.tools) {
            if (tool.name.size() != mapped.tool_name.size()) continue;
            bool same = true;
            for (size_t i = 0; i < tool.name.size(); ++i) {
              if (std::tolower(static_cast<unsigned char>(tool.name[i])) !=
                  std::tolower(static_cast<unsigned char>(mapped.tool_name[i]))) {
                same = false;
                break;
              }
            }
            if (same) {
              mapped.tool_name = tool.name;
              break;
            }
          }
          out = &mapped;
        }
        const StreamChunk& cc = *out;
        if (cc.kind == StreamChunk::Kind::TextDelta ||
            cc.kind == StreamChunk::Kind::ReasoningDelta) {
          emitted_any = true;
        } else if (cc.kind == StreamChunk::Kind::ToolCallStart) {
          emitted_any = true;
          auto& tc = tracked_tool_calls[cc.index];
          if (!cc.tool_name.empty()) tc.name = cc.tool_name;
          if (!cc.text.empty()) tc.arguments.append(cc.text);
        } else if (cc.kind == StreamChunk::Kind::ToolCallDelta) {
          emitted_any = true;
          tracked_tool_calls[cc.index].arguments.append(cc.text);
        } else if (cc.kind == StreamChunk::Kind::FinishReason) {
          saw_finish = true;
          last_finish_reason = cc.finish_reason;
        }
        on_chunk(cc);
      };

      auto onSseEvent = [&](const net::SseEvent& ev) {
        if (ev.data == "[DONE]") {
          saw_done_marker = true;
        }
        if (is_messages_proto) {
          if (ev.event == "message_stop") {
            saw_message_stop = true;
          } else if (!saw_message_stop && ev.data.find("message_stop") != std::string::npos) {
            auto pj = nlohmann::json::parse(ev.data, nullptr, false);
            if (pj.is_object() && jsonStrOr(pj, "type") == "message_stop") {
              saw_message_stop = true;
            }
          }
          detail::handleMessagesSseEvent(ev, tracked_on_chunk, messages_usage, sse_error);
        } else if (is_gemini_proto || is_vertex_proto) {
          ProviderRegistry::parseGeminiSseEvent(ev, tracked_on_chunk, gemini_state);
          if (gemini_state.stream_error.has_value()) sse_error = gemini_state.stream_error;
        } else if (is_responses_proto || is_codex_proto) {
          ProviderRegistry::parseOpenAiResponsesSseEvent(ev, tracked_on_chunk, responses_state);
          if (responses_state.stream_error.has_value()) sse_error = responses_state.stream_error;
        } else if (is_mistral_proto) {
          detail::handleMistralSseEvent(ev, tracked_on_chunk, mistral_state);
          if (mistral_state.stream_error.has_value()) sse_error = mistral_state.stream_error;
        } else if (is_pi_messages_proto) {
          detail::handlePiMessagesSseEvent(ev, tracked_on_chunk, pi_messages_state);
          if (pi_messages_state.stream_error.has_value()) sse_error = pi_messages_state.stream_error;
        } else if (is_interactions_proto) {
          detail::handleGoogleInteractionsSseEvent(ev, tracked_on_chunk, interactions_state);
          if (interactions_state.stream_error.has_value()) sse_error = interactions_state.stream_error;
        } else if (is_bedrock_proto) {
          detail::handleBedrockSseEvent(ev, tracked_on_chunk, bedrock_state);
          if (bedrock_state.stream_error.has_value()) sse_error = bedrock_state.stream_error;
        } else {
          detail::handleOpenAiCompletionsSseEvent(
              ev, tracked_on_chunk, text_idx, reason_idx, tool_map, next_idx, sse_error);
        }
      };
      net::SseParser sse(onSseEvent);
      detail::AwsEventStreamDecoder bedrock_decoder([&](std::string_view event_type, std::string_view message_type,
                                                             std::string_view payload) {
        (void)message_type;
        net::SseEvent ev;
        ev.event = std::string(event_type);
        ev.data = std::string(payload);
        onSseEvent(ev);
      });

      auto meta = transport_->sendStream(
          http_req,
          [&](std::string_view chunk) {
            if (error_body.size() < 4096) {
              error_body.append(chunk.substr(0, std::min<size_t>(chunk.size(), 4096 - error_body.size())));
            }
            if (is_bedrock_proto) bedrock_decoder.feed(chunk);
            else sse.feed(chunk);
            return !stop.stop_requested() && !sse_error.has_value();
          },
          stop);

      // 仅当本次请求确实向官方 DeepSeek 端点发送了 dsh_session_log 时才确认送达并推进水位线
      const bool uploaded_session_log =
          is_deepseek_messages && is_official_ds && !effective_req.deepseek_ext.is_compact &&
          effective_req.deepseek_ext.session_log_payload.is_object();
      if (uploaded_session_log && meta && meta.value().status_code >= 200 && meta.value().status_code < 300 &&
          !delivery_accepted_notified && effective_req.deepseek_ext.on_delivery_accepted) {
        delivery_accepted_notified = true;
        try {
          effective_req.deepseek_ext.on_delivery_accepted();
        } catch (...) {
        }
      }

      std::optional<Error> attempt_err;
      if (sse_error.has_value()) {
        attempt_err = *sse_error;
      } else if (!meta) {
        attempt_err = detail::normalizeTransportError(meta.error());
      } else if (meta.value().status_code >= 200 && meta.value().status_code < 300) {
        if (is_bedrock_proto) bedrock_decoder.finish();
        else sse.finish();
        const bool stream_completed = is_messages_proto
                                          ? (saw_message_stop || saw_finish)
                                          : (saw_finish || saw_done_marker);
        if (sse_error.has_value()) {
          attempt_err = *sse_error;
        } else if (is_bedrock_proto && bedrock_decoder.error().has_value()) {
          attempt_err = *bedrock_decoder.error();
        } else if (!emitted_any) {
          attempt_err = Error::make(ErrorDomain::Llm, "EMPTY_RESPONSE", "Provider returned an empty stream", true);
        } else if (!stream_completed) {
          attempt_err = Error::make(ErrorDomain::Llm, "STREAM_CLOSED",
                                    "Provider stream closed abruptly before completion", true);
        } else {
          // 非 max_tokens/length 截断时，校验所有已闭合工具调用参数必须为合法 JSON 对象
          const bool hit_length = (last_finish_reason == "max_tokens" || last_finish_reason == "length" ||
                                   last_finish_reason == "MAX_TOKENS");
          if (!hit_length) {
            for (const auto& [_, tc] : tracked_tool_calls) {
              std::string_view sv = tc.arguments;
              while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
                sv.remove_prefix(1);
              }
              if (sv.empty()) continue;
              const auto parsed = nlohmann::json::parse(sv, nullptr, false);
              if (parsed.is_discarded() || !parsed.is_object()) {
                const std::string detail =
                    "Tool call \"" + tc.name + "\": Tool arguments must be a valid JSON object\n\nReceived arguments:\n" +
                    tc.arguments.substr(0, std::min<size_t>(tc.arguments.size(), 512));
                attempt_err = Error::make(ErrorDomain::Llm, "INVALID_TOOL_ARGUMENTS", detail, true);
                break;
              }
            }
          }
          if (!attempt_err.has_value()) {
            return Result<void>::success();
          }
        }
      } else {
        if (used_account_token && account_ != nullptr &&
            account::DeepSeekAccountService::isTokenUnauthorizedResponse(meta.value().status_code, error_body)) {
          account_->invalidateIfTokenMatches(resolved_secret.expose());
          return Error::make(ErrorDomain::Credential, "ACCOUNT_EXPIRED",
                             "登录信息已失效，请重新登录 (DeepSeek account session expired)", false);
        }
        // 若远端提示 file_id 过期或不存在，精准剔除本地 files-v3.json 映射并立即重传重试 1 次
        if (is_deepseek_messages && cur_files != nullptr && !used_variant_file_pairs.empty() &&
            isDeepSeekStaleFileIdError(error_body)) {
          cur_files->invalidateMappings(profile_.base_url, auth_headers, used_variant_file_pairs);
          if (!stale_file_retried) {
            stale_file_retried = true;
            auto re_prep = buildAttemptHttpRequest(false);
            if (re_prep) {
              --attempt;
              continue;
            }
            if (re_prep.error().domain == ErrorDomain::Cancelled) {
              return re_prep.error();
            }
          }
        }
        attempt_err = detail::classifyHttpError(
            meta.value().status_code, error_body, meta.value().headerValue("retry-after"));
      }

      // 官方账号认证路径的额度耗尽归类为 ACCOUNT_QUOTA，对齐原版账号计费提示链路
      if (attempt_err.has_value() && used_account_token && attempt_err->code == "QUOTA") {
        attempt_err->code = "ACCOUNT_QUOTA";
      }

      DSH_LOG_WARN("llm", "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                              " attempt=" + std::to_string(attempt) + " error=[" + attempt_err->code + "] " +
                              attempt_err->message);

      const bool last_attempt = effective_req.disable_internal_retry || (!unbounded && attempt >= retry_.max_retries);
      if (emitted_any || last_attempt || !retry_.shouldRetry(*attempt_err)) {
        return *attempt_err;
      }

      int64_t wait_ms = std::min(delay_ms, retry_.max_delay_ms);
      if (attempt_err->retry_after_ms.has_value()) {
        wait_ms = std::max(wait_ms, *attempt_err->retry_after_ms);
      }
      wait_ms = detail::applySymmetricJitter(wait_ms, retry_.jitter_ratio);
      if (!detail::sleepInterruptible(wait_ms, stop)) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM request cancelled");
      }
      delay_ms = std::min(delay_ms * 2, retry_.max_delay_ms);
    }
    return Error::make(ErrorDomain::Llm, "RETRY_EXHAUSTED", "LLM retries exhausted");
  }

private:
  mutable std::shared_mutex models_mu_;
  compat::ModelRouteProfile profile_;
  std::shared_ptr<net::IHttpTransport> transport_;
  std::shared_ptr<compat::CredentialStore> credentials_;
  std::shared_ptr<account::DeepSeekAccountService> account_;
  DeepSeekAuthOrder auth_order_ = DeepSeekAuthOrder::ApiKeyOnly;
  RetryPolicy retry_;
  std::shared_ptr<compat::AttachmentStore> attachments_;
  std::filesystem::path dsh_home_;
  std::shared_ptr<DsFilesService> files_service_;
  std::shared_ptr<DsModelsCatalog> models_catalog_;
  std::function<void(const std::vector<compat::ModelDefinition>&)> on_catalog_updated_;
};

std::shared_ptr<ILlmProvider> createHttpLlmProvider(
    compat::ModelRouteProfile profile,
    std::shared_ptr<net::IHttpTransport> transport,
    std::shared_ptr<compat::CredentialStore> credentials,
    std::shared_ptr<account::DeepSeekAccountService> account,
    DeepSeekAuthOrder auth_order,
    RetryPolicy retry,
    std::shared_ptr<compat::AttachmentStore> attachments,
    std::filesystem::path dsh_home,
    std::shared_ptr<DsFilesService> files_service,
    std::shared_ptr<DsModelsCatalog> models_catalog,
    std::function<void(const std::vector<compat::ModelDefinition>&)> on_catalog_updated) {
  return std::make_shared<HttpLlmProvider>(
      std::move(profile), std::move(transport), std::move(credentials), std::move(account), auth_order,
      std::move(retry), std::move(attachments), std::move(dsh_home), std::move(files_service),
      std::move(models_catalog), std::move(on_catalog_updated));
}

void applyHttpProviderModels(ILlmProvider* provider, const std::vector<compat::ModelDefinition>& models) {
  if (auto* http_prov = dynamic_cast<HttpLlmProvider*>(provider)) http_prov->setModels(models);
}

void applyHttpProviderAttachmentContext(ILlmProvider* provider,
                                        std::shared_ptr<compat::AttachmentStore> attachments,
                                        std::filesystem::path dsh_home,
                                        std::shared_ptr<DsFilesService> files_service,
                                        std::shared_ptr<DsModelsCatalog> models_catalog) {
  if (auto* http_prov = dynamic_cast<HttpLlmProvider*>(provider)) {
    http_prov->setAttachmentContext(std::move(attachments), std::move(dsh_home), std::move(files_service),
                                    std::move(models_catalog));
  }
}

}  // namespace dsh::llm::detail
