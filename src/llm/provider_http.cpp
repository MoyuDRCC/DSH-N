#include "llm/provider_internal.h"
#include "llm/output_cap.h"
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
#include "llm/provider_http_internal.h"

namespace dsh::llm::detail {

Result<void> HttpLlmProvider::generateStream(const GenerateRequest& req,
                                             const ChunkCallback& on_chunk,
                                             std::stop_token stop) {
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
    const CatalogProviderSpec* catalog_provider = findBuiltinProviderSpec(profile_.provider_id);
    const CatalogModelSpec* catalog_model =
        catalog_provider ? findBuiltinModelSpec(*catalog_provider, effective_req.selection.model) : nullptr;
    // 目录条目补齐路由模型未声明的能力（profile 显式字段优先），无 profile_.models 的路由同样按目录上下文窗口拟合
    if (catalog_model != nullptr) {
      const compat::ModelDefinition catalog_def = builtinModelToDefinition(*catalog_model);
      if (!has_matched_model) {
        matched_model = catalog_def;
        has_matched_model = true;
      } else {
        if (matched_model.context_window <= 0) matched_model.context_window = catalog_def.context_window;
        if (matched_model.max_tokens <= 0) matched_model.max_tokens = catalog_def.max_tokens;
        if (matched_model.input_modalities.empty()) matched_model.input_modalities = catalog_def.input_modalities;
        if (!matched_model.reasoning_efforts_specified && !matched_model.has_reasoning_efforts &&
            matched_model.reasoning_efforts.empty()) {
          matched_model.reasoning_efforts_specified = catalog_def.reasoning_efforts_specified;
          matched_model.has_reasoning_efforts = catalog_def.has_reasoning_efforts;
          matched_model.reasoning_efforts = catalog_def.reasoning_efforts;
        }
      }
    }
    const compat::ModelDefinition* mdef = has_matched_model ? &matched_model : nullptr;
    // 纯文本模型：历史图片按上游替换为稳定文本占位，只改请求副本，不改动持久会话。
    if (mdef != nullptr && !mdef->input_modalities.empty() &&
        std::none_of(mdef->input_modalities.begin(), mdef->input_modalities.end(),
                     [](const std::string& modality) { return modality == "image"; })) {
      for (auto& msg : effective_req.messages) {
        for (auto& block : msg.content) {
          if (block.type != ContentBlock::Type::Image) continue;
          const std::string digest = bareSha256Hex(block.image_hash).substr(0, 8);
          ContentBlock placeholder;
          placeholder.type = ContentBlock::Type::Text;
          placeholder.text = "[image omitted because this model accepts text only; attachment sha256:" + digest + "]";
          block = std::move(placeholder);
        }
      }
    }
    const bool model_disables_reasoning =
        (mdef != nullptr && mdef->reasoning_efforts_specified && !mdef->has_reasoning_efforts);
    if (mdef != nullptr && mdef->max_tokens > 0 && effective_req.selection.max_tokens > mdef->max_tokens) {
      effective_req.selection.max_tokens = mdef->max_tokens;
    }
    // 共同层 fitted output cap：只改请求副本；保留原 header/selection。配置低于 1024 时不抬升。
    std::optional<int64_t> fitted_finish_max_tokens;
    if (mdef != nullptr && mdef->context_window > 0 && effective_req.selection.max_tokens > 0) {
      const int64_t configured = effective_req.selection.max_tokens;
      const int64_t input_tokens = estimateRequestInputTokens(effective_req);
      const int64_t lowered = fittedRequestCap(configured, mdef->context_window, input_tokens);
      if (lowered < configured) {
        effective_req.selection.max_tokens = static_cast<int>(lowered);
        fitted_finish_max_tokens = lowered;
      }
    }

    // 内置目录的逐模型方言/模型级 baseUrl/请求头来自锁定快照；自定义路由仍只使用 profile 字段。
    // route 显式声明的 api 覆盖该路由所有模型；未显式声明（api_explicit=false）则每个目录模型走自己的协议。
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

    // baseURLEnv / {ENV} 占位符只读进程环境变量：不能从 .credentials.yaml 取同名的托管凭据（如 AZURE_OPENAI_API_KEY 之类的误用）。
    auto resolveEnvVar = [&](std::string_view name) -> std::string {
      if (name.empty()) return {};
      const std::string key(name);
      // Cloudflare 的 api-key 记录可携带 env 映射（账号 / 网关 ID）；记录里的 env 并入该 provider 的解析环境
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
    // 认证环境同时看 CredentialStore（.credentials.yaml/.env 图层）与进程环境；先解析凭据层。
    auto resolveAuthEnv = [this](std::string_view name) { return this->resolveAuthEnv(name); };
    auto loadAwsProfileByName = [this](const std::string& profile_name) {
      return this->loadAwsProfileByName(profile_name);
    };
    auto loadAwsProfile = [this]() { return this->loadAwsProfile(); };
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
      // 目录路由未写 baseURL 时沿用已安装目录的端点（逐模型 baseUrl）；DSH-N 设置页会把目录默认值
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
        // Azure openai-completions：generic OpenAI SDK 直接 base + /chat/completions，模型字段即部署名。
        if (!path_part.ends_with("/chat/completions")) path_part += "/chat/completions";
        endpoint = path_part + suffix_part;
      }
    } else if (use_catalog_model_base) {
      // SDK 以模型的 baseUrl 字面值为前缀追加协议路径（OpenAI SDK 不再补 /v1；Copilot 无版本前缀）。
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

    HttpAuthState auth;
    if (auto auth_res = resolveAuth(wire_protocol, endpoint, catalog_provider, is_azure_responses,
                                    is_deepseek_messages, is_gemini_proto, is_codex_proto,
                                    vertex_use_adc, vertex_adc_path, vertex_adc_json, stop, auth);
        !auth_res) {
      return auth_res.error();
    }
    const bool is_official_ds = auth.is_official_ds;
    auto& auth_headers = auth.auth_headers;
    auto& anthropic_oauth_beta = auth.anthropic_oauth_beta;
    const bool used_aws_sigv4 = auth.used_aws_sigv4;
    const std::string& aws_access_key = auth.aws_access_key;
    const std::string& aws_secret_key = auth.aws_secret_key;
    const std::string& aws_session_token = auth.aws_session_token;
    const std::string& codex_account_id = auth.codex_account_id;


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
      detail::GeminiWireOptions gemini_wire;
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
          // OAuth 令牌必须携带 Claude Code 的 oauth beta
          beta_flags.emplace_back("claude-code-20250219");
          beta_flags.emplace_back("oauth-2025-04-20");
          // 且系统提示首位固定为 Claude Code 身份块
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
        // 目录 compat.thinkingConfig / requiresToolCallId 优先；无声明的自定义路由沿用 pi-ai 的模型 ID 回退。
        if (catalog_model != nullptr && !catalog_model->thinking_config.empty()) {
          gemini_wire.uses_thinking_level = catalog_model->thinking_config == "level";
        } else {
          gemini_wire.uses_thinking_level = detail::usesGeminiThinkingLevel(effective_req.selection.model);
        }
        const int tool_id_mode = catalog_model != nullptr ? catalog_model->requires_tool_call_id : -1;
        gemini_wire.requires_tool_call_id =
            tool_id_mode >= 0 ? tool_id_mode == 1 : detail::geminiRequiresToolCallId(effective_req.selection.model);
        gemini_wire.thinking_budgets = profile_.thinking_budgets.empty() ? nullptr : &profile_.thinking_budgets;
        body_json = detail::serializeGeminiBodyEx(effective_req, reasoning_spec, gemini_wire);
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
        // OpenRouter 路由下的 Anthropic 模型自动附加三段 cache_control 断点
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

      // supportsLongCacheRetention：目录模型用锁定快照值；自定义路由按 openai-completions 的主机探测规则保守判定。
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
                     ": cacheRetention is not applicable to google-generative-ai (pi-ai 1.12.0) and has no effect");
      }
      // cacheRetention 消费：none 抑制缓存字段；long 仅在模型支持时下发 24h 保留；Anthropic 路由按显式 short/long 附加 cache_control 断点。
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
          // 只给末尾 user/system 消息挂缓存断点；assistant 消息（预填/工具回合）不挂。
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
      // thinkingBudgets：Anthropic 覆盖 thinking.budget_tokens；Gemini 预算型模型已在序列化时消费；其余协议给出显式诊断。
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
            if (gemini_wire.uses_thinking_level) {
              warnOnce("budget-level-" + profile_.provider_id + "-" + effective_req.selection.model,
                       "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                           ": thinkingBudgets is ignored for Gemini thinking-level models (pi-ai only honors it for thinkingBudget models)");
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
      // 传输层总时限取提供方 timeoutMs 与调用方显式总时限中的更紧者；timeoutMs 是整次请求超时预算。
      int64_t total_timeout_ms = 0;
      if (profile_.timeout_ms.has_value() && *profile_.timeout_ms > 0) total_timeout_ms = *profile_.timeout_ms;
      if (effective_req.total_timeout_ms > 0 &&
          (total_timeout_ms == 0 || effective_req.total_timeout_ms < total_timeout_ms)) {
        total_timeout_ms = effective_req.total_timeout_ms;
      }
      http_req.total_timeout_ms = total_timeout_ms;
      http_req.allow_redirects = false;
      // 所有 LLM 请求统一发送产品 User-Agent
      http_req.headers.emplace_back("User-Agent", net::defaultUserAgent());
      http_req.headers.emplace_back("Content-Type", "application/json");
      http_req.headers.emplace_back("Accept", "text/event-stream");
      if (is_bedrock_proto) upsertHeader(http_req.headers, "Accept", "application/vnd.amazon.eventstream");
      if (is_codex_proto) http_req.headers.emplace_back("originator", "pi");
      // 目录模型自带的请求头（Copilot 客户端标识、NVIDIA NVCF 等）；协议/认证保留头稍后由认证与协议层覆盖。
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
      // 路由自定义请求头：排在模型自带头之后、认证头之前。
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
      // 协议自动头一律 upsert：与 route headers / 模型 headers 同名时替换而不是重复。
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

    ChunkCallback effective_on_chunk = on_chunk;
    if (fitted_finish_max_tokens.has_value()) {
      const int64_t cap = *fitted_finish_max_tokens;
      effective_on_chunk = [on_chunk, cap](const StreamChunk& chunk) {
        if (chunk.kind == StreamChunk::Kind::FinishReason &&
            (chunk.finish_reason == "length" || chunk.finish_reason == "max_tokens" ||
             chunk.finish_reason == "max-tokens")) {
          StreamChunk adjusted = chunk;
          adjusted.finish_max_tokens = cap;
          on_chunk(adjusted);
          return;
        }
        on_chunk(chunk);
      };
    }
    return runStreamAttempts(effective_req, effective_on_chunk, http_req, buildAttemptHttpRequest, wire_protocol, auth,
                             is_deepseek_messages, is_official_ds, is_messages_proto, is_gemini_proto,
                             is_vertex_proto, is_responses_proto, is_codex_proto, is_mistral_proto,
                             is_pi_messages_proto, is_interactions_proto, is_bedrock_proto, cur_files,
                             used_variant_file_pairs, stop);
  }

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
