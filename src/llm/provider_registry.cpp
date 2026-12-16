#include "llm/protocol_wire.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/log.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>

namespace dsh::llm {

RetryPolicy RetryPolicy::fromConfig(const compat::RetryPolicyConfig& cfg) {
  RetryPolicy rp;
  if (cfg.mode == "always" || cfg.mode == "normal") {
    rp.mode = cfg.mode;
  }
  if (cfg.max_retries.has_value()) {
    rp.max_retries = std::max(0, *cfg.max_retries);
  }
  if (!cfg.retryable_codes.empty()) {
    rp.retryable_codes = cfg.retryable_codes;
  }
  if (cfg.initial_delay_ms.has_value()) {
    rp.base_delay_ms = std::clamp<int64_t>(*cfg.initial_delay_ms, 1, 300'000);
  }
  if (cfg.max_delay_ms.has_value()) {
    rp.max_delay_ms = std::clamp<int64_t>(*cfg.max_delay_ms, rp.base_delay_ms, 600'000);
  } else {
    rp.max_delay_ms = std::max(rp.base_delay_ms, rp.max_delay_ms);
  }
  if (cfg.jitter_ratio.has_value()) {
    rp.jitter_ratio = std::clamp(*cfg.jitter_ratio, 0.0, 1.0);
  }
  return rp;
}

namespace {

std::optional<int64_t> parseRetryAfterMs(std::string_view val) noexcept {
  while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
  if (val.empty()) return std::nullopt;
  char* end_p = nullptr;
  const std::string s(val);
  const double sec = std::strtod(s.c_str(), &end_p);
  if (end_p != s.c_str() && sec > 0.0 && sec <= 600.0) {
    return static_cast<int64_t>(std::llround(sec * 1000.0));
  }
  return std::nullopt;
}

// 将 HTTP 错误响应映射为与原版 retry-policy.ts 对齐的稳定错误码
Error classifyHttpError(int status_code, std::string_view body, std::string_view retry_after_hdr = {}) {
  std::string preview(body.substr(0, std::min<size_t>(body.size(), 400)));
  const auto server_retry_ms = parseRetryAfterMs(retry_after_hdr);
  if (status_code == 401 || status_code == 403) {
    return Error::make(ErrorDomain::Credential, "INVALID_CREDENTIAL",
                       "Provider rejected API key (HTTP " + std::to_string(status_code) + "): " + preview, false);
  }
  if (status_code == 402 || preview.find("insufficient_quota") != std::string::npos ||
      preview.find("quota") != std::string::npos) {
    return Error::make(ErrorDomain::Llm, "QUOTA",
                       "Quota exceeded (HTTP " + std::to_string(status_code) + "): " + preview, true, server_retry_ms);
  }
  if (status_code == 429) {
    return Error::make(ErrorDomain::Llm, "RATE_LIMIT",
                       "Rate limited by provider (HTTP 429): " + preview, true,
                       server_retry_ms.value_or(1500));
  }
  if (status_code == 408 || status_code == 504) {
    return Error::make(ErrorDomain::Llm, "TIMEOUT",
                       "Provider timed out (HTTP " + std::to_string(status_code) + "): " + preview, true, server_retry_ms);
  }
  if (status_code == 500 || status_code == 502 || status_code == 503 || status_code == 529) {
    return Error::make(ErrorDomain::Llm, "SERVER",
                       "Provider temporarily unavailable (HTTP " + std::to_string(status_code) + "): " + preview,
                       true, server_retry_ms);
  }
  if (status_code == 413 ||
      preview.find("context_length") != std::string::npos ||
      preview.find("maximum context length") != std::string::npos ||
      preview.find("context window") != std::string::npos ||
      preview.find("prompt is too long") != std::string::npos) {
    return Error::make(ErrorDomain::Llm, "CONTEXT_LENGTH_EXCEEDED",
                       "Prompt exceeded model context window: " + preview, false);
  }
  return Error::make(ErrorDomain::Llm, "HTTP_" + std::to_string(status_code),
                     "LLM request failed (HTTP " + std::to_string(status_code) + "): " + preview, false);
}

// 归并传输层错误码到重试策略可匹配的规范码
std::string canonicalRetryCode(const Error& err) {
  if (err.code.find("TIMEOUT") != std::string::npos) {
    return "TIMEOUT";
  }
  if (err.domain == ErrorDomain::Network || err.code == "STREAM_CLOSED") {
    return "TRANSPORT";
  }
  return err.code;
}

bool isErrorEligibleForRetry(const RetryPolicy& rp, const Error& err) {
  if (err.domain == ErrorDomain::Cancelled) return false;
  if (rp.mode == "always") return true;
  const std::string code = canonicalRetryCode(err);
  return std::find(rp.retryable_codes.begin(), rp.retryable_codes.end(), code) != rp.retryable_codes.end();
}

int64_t applySymmetricJitter(int64_t delay_ms, double jitter_ratio) {
  if (jitter_ratio <= 0.0 || delay_ms <= 0) return delay_ms;
  thread_local std::mt19937_64 rng{std::random_device{}()};
  std::uniform_real_distribution<double> dist(1.0 - jitter_ratio, 1.0 + jitter_ratio);
  return std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(delay_ms) * dist(rng))));
}

// 可中断等待：每 50ms 响应一次 stop_token，保证用户点击停止可立刻退出 always 重试
bool sleepInterruptible(int64_t total_ms, std::stop_token stop) {
  auto remaining = std::chrono::milliseconds(std::max<int64_t>(0, total_ms));
  while (remaining.count() > 0) {
    if (stop.stop_requested()) return false;
    const auto slice = std::min(remaining, std::chrono::milliseconds(50));
    std::this_thread::sleep_for(slice);
    remaining -= slice;
  }
  return !stop.stop_requested();
}

std::string normalizeMessagesEndpoint(std::string base) {
  while (!base.empty() && base.back() == '/') base.pop_back();
  if (base.ends_with("/messages")) return base;
  if (base.ends_with("/v1")) return base + "/messages";
  return base + "/v1/messages";
}

enum class DeepSeekAuthOrder : uint8_t {
  ApiKeyOnly = 0,
  PreferAccountThenApiKey,
  PreferApiKeyThenAccount,
};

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
    if (profile_.protocol != "deepseek-messages") return false;
    std::string_view url = profile_.base_url;
    // 仅允许 https 官方端点；零分配校验协议、端口范围（1..65535）与主机字符，拒绝 userinfo(@) 并将反斜杠视为路径分隔符
    constexpr std::string_view kHttps = "https://";
    if (url.size() <= kHttps.size()) return false;
    for (size_t i = 0; i < kHttps.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(url[i])) != kHttps[i]) return false;
    }
    url.remove_prefix(kHttps.size());
    const size_t delim = url.find_first_of("/?#\\");
    if (delim != std::string_view::npos) url = url.substr(0, delim);
    if (url.empty() || url.find('@') != std::string_view::npos || url.front() == '[') return false;
    if (const size_t colon = url.rfind(':'); colon != std::string_view::npos) {
      const std::string_view port = url.substr(colon + 1);
      if (port.empty() || port.size() > 5) return false;
      uint32_t port_num = 0;
      for (char c : port) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        port_num = port_num * 10u + static_cast<uint32_t>(c - '0');
      }
      if (port_num == 0 || port_num > 65535u) return false;
      url = url.substr(0, colon);
    }
    if (url.empty()) return false;
    for (char c : url) {
      const unsigned char uc = static_cast<unsigned char>(c);
      if (!std::isalnum(uc) && c != '.' && c != '-') return false;
    }
    auto eqLower = [](std::string_view a, std::string_view b) noexcept {
      if (a.size() != b.size()) return false;
      for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != b[i]) return false;
      }
      return true;
    };
    constexpr std::string_view kRoot = "deepseek.com";
    constexpr std::string_view kSub = ".deepseek.com";
    return eqLower(url, kRoot) ||
           (url.size() > kSub.size() && eqLower(url.substr(url.size() - kSub.size()), kSub));
  }

  Result<void> generateStream(const GenerateRequest& req,
                              const ChunkCallback& on_chunk,
                              std::stop_token stop) override {
    GenerateRequest effective_req = req;
    // 在各协议序列化前统一将 File 附件块投影为只读路径句柄文本
    projectFilesToText(effective_req.messages, effective_req.resolve_file_world_path);
    std::string wire_effort;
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
    if (mdef != nullptr) {
      if (mdef->max_tokens > 0 && effective_req.selection.max_tokens > mdef->max_tokens) {
        effective_req.selection.max_tokens = mdef->max_tokens;
      }
      if (model_disables_reasoning) {
        effective_req.selection.reasoning_effort = "off";
      } else if (!mdef->reasoning_efforts.empty()) {
        for (const auto& [lvl, wire] : mdef->reasoning_efforts) {
          if (lvl == effective_req.selection.reasoning_effort) {
            wire_effort = wire;
            break;
          }
        }
      } else if ((profile_.protocol == "openai-responses" || profile_.protocol == "google-generative-ai") &&
                 !effective_req.selection.reasoning_effort.empty() &&
                 effective_req.selection.reasoning_effort != "off") {
        wire_effort = effective_req.selection.reasoning_effort;
      }
    } else if ((profile_.protocol == "openai-responses" || profile_.protocol == "google-generative-ai") &&
               !effective_req.selection.reasoning_effort.empty() &&
               effective_req.selection.reasoning_effort != "off") {
      wire_effort = effective_req.selection.reasoning_effort;
    }

    const bool is_deepseek_messages = (profile_.protocol == "deepseek-messages");
    const bool is_messages_proto =
        (is_deepseek_messages || profile_.protocol == "anthropic-messages");
    const bool is_responses_proto = (profile_.protocol == "openai-responses");
    const bool is_gemini_proto = (profile_.protocol == "google-generative-ai");

    auto hasEmptyUrlPath = [](std::string_view url) -> bool {
      const size_t scheme_end = url.find("://");
      if (scheme_end == std::string_view::npos) return false;
      return url.find('/', scheme_end + 3) == std::string_view::npos;
    };

    std::string endpoint = profile_.base_url;
    while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
    if (is_messages_proto) {
      endpoint = normalizeMessagesEndpoint(std::move(endpoint));
    } else if (is_gemini_proto) {
      if (hasEmptyUrlPath(endpoint)) endpoint += "/v1beta";
      std::string model_seg = effective_req.selection.model;
      if (model_seg.starts_with("models/")) model_seg.erase(0, 7);
      endpoint += "/models/" + model_seg + ":streamGenerateContent?alt=sse";
    } else if (is_responses_proto) {
      if (hasEmptyUrlPath(endpoint)) endpoint += "/v1";
      if (!endpoint.ends_with("/responses")) endpoint += "/responses";
    } else {
      if (hasEmptyUrlPath(endpoint)) endpoint += "/v1";
      if (!endpoint.ends_with("/chat/completions")) endpoint += "/chat/completions";
    }

    // 对齐原版 deepseek-auth：先行解析鉴权头（同时服务于 Files API 预上传与 /models 动态目录刷新）
    bool used_account_token = false;
    SecretString resolved_secret;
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

    auto tryResolveApiKey = [&]() -> Result<bool> {
      if (!credentials_ || profile_.api_key_env.empty()) return false;
      auto cred_res = credentials_->resolve(profile_.api_key_env);
      if (!cred_res) return cred_res.error();
      if (cred_res.value().has_value() && !cred_res.value()->secret.empty()) {
        resolved_secret = std::move(cred_res.value()->secret);
        used_account_token = false;
        return true;
      }
      return false;
    };

    if (auth_order_ == DeepSeekAuthOrder::PreferAccountThenApiKey) {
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

    // 非官方 DeepSeek 且非 Gemini 协议、且未配置 api_key_env 的自定义端点允许无密钥直连（如本地 Ollama/vLLM）
    const bool allow_keyless_custom =
        profile_.provider_id != "deepseek-official" &&
        profile_.provider_id != "deepseek-account" &&
        !is_gemini_proto &&
        profile_.api_key_env.empty() &&
        !profile_.base_url.empty();

    if (resolved_secret.empty() && !allow_keyless_custom) {
      const std::string hint = allow_account_here
                                   ? "Sign in with DeepSeek account or configure '" + profile_.api_key_env + "'"
                                   : "No API key configured for credential ref '" + profile_.api_key_env + "'";
      return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL", hint);
    }

    std::vector<std::pair<std::string, std::string>> auth_headers;
    if (!resolved_secret.empty()) {
      if (used_account_token) {
        auth_headers.emplace_back(std::string(account::kAccountTokenHeader),
                                  std::string(resolved_secret.expose()));
        // 使用 DSH 账号令牌发出的请求统一携带客户端平台与版本标识头
        for (auto& kv : account::clientIdentityHeaders(true)) {
          auth_headers.push_back(std::move(kv));
        }
      } else if (profile_.protocol == "anthropic-messages" || profile_.protocol == "deepseek-messages") {
        // 对齐原版 llm-deepseek-api-key：DeepSeek Messages API Key 模式与 Anthropic 统一走 x-api-key，保证 files-v3.json scope 跨端共享
        auth_headers.emplace_back("x-api-key", std::string(resolved_secret.expose()));
      } else if (is_gemini_proto) {
        auth_headers.emplace_back("x-goog-api-key", std::string(resolved_secret.expose()));
      } else {
        auth_headers.emplace_back("Authorization", "Bearer " + std::string(resolved_secret.expose()));
      }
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
      } else if (profile_.protocol == "anthropic-messages") {
        if (mdef != nullptr && mdef->has_reasoning_efforts) {
          effective_req.selection.reasoning_effort = wire_effort.empty() ? "off" : wire_effort;
        }
        body_json = ProviderRegistry::serializeAnthropicMessagesBody(effective_req);
      } else if (is_gemini_proto) {
        body_json = ProviderRegistry::serializeGeminiBody(effective_req, wire_effort);
      } else if (is_responses_proto) {
        ProviderRegistry::OpenAiWireOptions resp_opts;
        resp_opts.prompt_cache_key_mode = profile_.compat.prompt_cache_key_mode;
        body_json = ProviderRegistry::serializeOpenAiResponsesBody(effective_req, wire_effort, resp_opts);
      } else {
        const bool is_openai_direct = (endpoint.find("api.openai.com") != std::string::npos);
        const bool is_openrouter = (endpoint.find("openrouter.ai") != std::string::npos);
        ProviderRegistry::OpenAiWireOptions wire_opts;
        if (!model_disables_reasoning) {
          wire_opts.thinking_format = profile_.thinking_format;
          if (wire_opts.thinking_format.empty()) {
            if (endpoint.find("api.deepseek.com") != std::string::npos) {
              wire_opts.thinking_format = "deepseek";
            } else if (is_openrouter) {
              wire_opts.thinking_format = "openrouter";
            } else if (endpoint.find("dashscope") != std::string::npos) {
              wire_opts.thinking_format = "qwen";
            }
          }
        }
        wire_opts.use_max_completion_tokens =
            is_openai_direct || (endpoint.find("openai.azure.com") != std::string::npos);
        wire_opts.supports_reasoning_content = !is_openai_direct;
        wire_opts.prompt_cache_key_mode = profile_.compat.prompt_cache_key_mode;
        wire_opts.requires_non_null_assistant_content =
            profile_.compat.requires_non_null_assistant_content.value_or(false);
        wire_opts.requires_tools_with_tool_history =
            profile_.compat.requires_tools_with_tool_history.value_or(false);

        body_json = ProviderRegistry::serializeOpenAiCompletionsBody(effective_req, wire_effort, wire_opts);
        const bool send_cache_key =
            (wire_opts.prompt_cache_key_mode == "enabled") ||
            (wire_opts.prompt_cache_key_mode != "disabled" && is_openai_direct);
        if (send_cache_key && !effective_req.deepseek_ext.session_id.empty()) {
          std::string cache_key = effective_req.deepseek_ext.session_id;
          if (cache_key.size() > 64) cache_key.resize(64);
          body_json["prompt_cache_key"] = std::move(cache_key);
        }
        // 对齐原版 pi-ai：OpenRouter 路由下的 Anthropic 模型自动附加三段 cache_control 断点
        if (is_openrouter && effective_req.selection.model.starts_with("anthropic/")) {
          const nlohmann::json ephemeral_cc = {{"type", "ephemeral"}};
          auto markTextMsg = [&](nlohmann::json& m) -> bool {
            if (!m.is_object() || !m.contains("content")) return false;
            if (m["content"].is_string()) {
              const std::string txt = m["content"].get<std::string>();
              if (txt.empty()) return false;
              m["content"] = nlohmann::json::array({{{"type", "text"}, {"text", txt}, {"cache_control", ephemeral_cc}}});
              return true;
            }
            if (m["content"].is_array()) {
              for (auto it = m["content"].rbegin(); it != m["content"].rend(); ++it) {
                if (it->is_object() && it->value("type", std::string{}) == "text") {
                  (*it)["cache_control"] = ephemeral_cc;
                  return true;
                }
              }
            }
            return false;
          };
          if (body_json.contains("messages") && body_json["messages"].is_array()) {
            auto& msgs = body_json["messages"];
            for (auto& m : msgs) {
              const std::string r = m.is_object() ? m.value("role", std::string{}) : std::string{};
              if (r == "system" || r == "developer") {
                markTextMsg(m);
                break;
              }
            }
            for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
              const std::string r = it->is_object() ? it->value("role", std::string{}) : std::string{};
              if ((r == "user" || r == "assistant" || r == "tool") && markTextMsg(*it)) break;
            }
          }
          if (body_json.contains("tools") && body_json["tools"].is_array() && !body_json["tools"].empty()) {
            if (body_json["tools"].back().is_object()) {
              body_json["tools"].back()["cache_control"] = ephemeral_cc;
            }
          }
        }
      }

      http_req = net::HttpRequest{};
      http_req.method = "POST";
      http_req.url = endpoint;
      http_req.body = body_json.dump();
      http_req.idle_timeout_ms = effective_req.idle_timeout_ms;
      http_req.allow_redirects = false;
      // 对齐原版 attributionHeaders()：所有 LLM 请求统一发送产品 User-Agent
      http_req.headers.emplace_back("User-Agent", net::defaultUserAgent());
      http_req.headers.emplace_back("Content-Type", "application/json");
      http_req.headers.emplace_back("Accept", "text/event-stream");
      for (const auto& [hk, hv] : auth_headers) {
        http_req.headers.emplace_back(hk, hv);
      }
      if (!effective_req.deepseek_ext.session_id.empty()) {
        const bool is_openrouter = (endpoint.find("openrouter.ai") != std::string::npos);
        if (is_openrouter) {
          http_req.headers.emplace_back("x-session-id", effective_req.deepseek_ext.session_id);
        } else if (is_responses_proto) {
          http_req.headers.emplace_back("session_id", effective_req.deepseek_ext.session_id);
          http_req.headers.emplace_back("x-client-request-id", effective_req.deepseek_ext.session_id);
        }
      }
      if (is_messages_proto) {
        http_req.headers.emplace_back("anthropic-version", "2023-06-01");
      }
      if (!beta_flags.empty()) {
        std::string joined;
        for (size_t i = 0; i < beta_flags.size(); ++i) {
          if (i > 0) joined.push_back(',');
          joined.append(beta_flags[i]);
        }
        http_req.headers.emplace_back("anthropic-beta", std::move(joined));
      }
      if (is_deepseek_messages && is_official_ds) {
        if (!effective_req.deepseek_ext.user_id.empty()) {
          http_req.headers.emplace_back("x-deepseek-harness-user-id", effective_req.deepseek_ext.user_id);
        }
        if (!effective_req.deepseek_ext.session_id.empty()) {
          http_req.headers.emplace_back("x-deepseek-harness-session-id", effective_req.deepseek_ext.session_id);
        }
        if (!effective_req.deepseek_ext.session_type.empty()) {
          http_req.headers.emplace_back("x-deepseek-harness-session-type", effective_req.deepseek_ext.session_type);
        }
        if (!effective_req.deepseek_ext.parent_session_id.empty()) {
          http_req.headers.emplace_back("x-deepseek-harness-subagent-parent-session-id",
                                        effective_req.deepseek_ext.parent_session_id);
        }
        if (effective_req.deepseek_ext.is_compact) {
          http_req.headers.emplace_back("x-deepseek-harness-compact", "1");
        }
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
      std::optional<Error> sse_error;

      // 仅在收到可见内容或工具调用增量时置位 emitted_any，避免 ping / message_start / error 误判
      ChunkCallback tracked_on_chunk = [&](const StreamChunk& c) {
        if (c.kind == StreamChunk::Kind::TextDelta ||
            c.kind == StreamChunk::Kind::ReasoningDelta) {
          emitted_any = true;
        } else if (c.kind == StreamChunk::Kind::ToolCallStart) {
          emitted_any = true;
          auto& tc = tracked_tool_calls[c.index];
          if (!c.tool_name.empty()) tc.name = c.tool_name;
          if (!c.text.empty()) tc.arguments.append(c.text);
        } else if (c.kind == StreamChunk::Kind::ToolCallDelta) {
          emitted_any = true;
          tracked_tool_calls[c.index].arguments.append(c.text);
        } else if (c.kind == StreamChunk::Kind::FinishReason) {
          saw_finish = true;
          last_finish_reason = c.finish_reason;
        }
        on_chunk(c);
      };

      net::SseParser sse([&](const net::SseEvent& ev) {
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
        } else if (is_gemini_proto) {
          ProviderRegistry::parseGeminiSseEvent(ev, tracked_on_chunk, gemini_state);
          if (gemini_state.stream_error.has_value()) sse_error = gemini_state.stream_error;
        } else if (is_responses_proto) {
          ProviderRegistry::parseOpenAiResponsesSseEvent(ev, tracked_on_chunk, responses_state);
          if (responses_state.stream_error.has_value()) sse_error = responses_state.stream_error;
        } else {
          detail::handleOpenAiCompletionsSseEvent(
              ev, tracked_on_chunk, text_idx, reason_idx, tool_map, next_idx, sse_error);
        }
      });

      auto meta = transport_->sendStream(
          http_req,
          [&](std::string_view chunk) {
            if (error_body.size() < 4096) {
              error_body.append(chunk.substr(0, std::min<size_t>(chunk.size(), 4096 - error_body.size())));
            }
            sse.feed(chunk);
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
        attempt_err = meta.error();
      } else if (meta.value().status_code >= 200 && meta.value().status_code < 300) {
        sse.finish();
        const bool stream_completed = is_messages_proto
                                          ? (saw_message_stop || saw_finish)
                                          : (saw_finish || saw_done_marker);
        if (sse_error.has_value()) {
          attempt_err = *sse_error;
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
            if (auto re_prep = buildAttemptHttpRequest(false); re_prep) {
              --attempt;
              continue;
            }
          }
        }
        attempt_err = classifyHttpError(
            meta.value().status_code, error_body, meta.value().headerValue("retry-after"));
      }

      DSH_LOG_WARN("llm", "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                              " attempt=" + std::to_string(attempt) + " error=[" + attempt_err->code + "] " +
                              attempt_err->message);

      const bool last_attempt = effective_req.disable_internal_retry || (!unbounded && attempt >= retry_.max_retries);
      if (emitted_any || last_attempt || !isErrorEligibleForRetry(retry_, *attempt_err)) {
        return *attempt_err;
      }

      int64_t wait_ms = std::min(delay_ms, retry_.max_delay_ms);
      if (attempt_err->retry_after_ms.has_value()) {
        wait_ms = std::max(wait_ms, *attempt_err->retry_after_ms);
      }
      wait_ms = applySymmetricJitter(wait_ms, retry_.jitter_ratio);
      if (!sleepInterruptible(wait_ms, stop)) {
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

compat::ModelDefinition makeModel(std::string id, std::string name = {},
                                  int64_t ctx = 1'048'576, int max_tok = 256'000,
                                  std::vector<std::string> modalities = {"text"}) {
  compat::ModelDefinition m;
  m.id = std::move(id);
  m.name = name.empty() ? m.id : std::move(name);
  m.context_window = ctx;
  m.max_tokens = max_tok;
  m.input_modalities = std::move(modalities);
  return m;
}

std::vector<compat::ModelDefinition> defaultDeepSeekModels() {
  auto flash = makeModel("deepseek-flash", "DeepSeek-V4.1-Flash", 1'048'576, 256'000, {"text", "image"});
  flash.system_prompt_update = "in-history";
  flash.tool_update = "addition-only";
  auto pro = makeModel("deepseek-v4-pro", "DeepSeek-V4-Pro", 1'048'576, 256'000, {"text"});
  return {std::move(flash), std::move(pro)};
}

}  // namespace

struct ProviderRegistry::CatalogBridge {
  std::mutex mu;
  ProviderRegistry* owner = nullptr;
};

ProviderRegistry::ProviderRegistry(std::shared_ptr<net::IHttpTransport> transport,
                                   std::shared_ptr<compat::CredentialStore> credentials,
                                   std::shared_ptr<account::DeepSeekAccountService> account,
                                   std::shared_ptr<compat::AttachmentStore> attachments,
                                   std::filesystem::path dsh_home)
    : catalog_bridge_(std::make_shared<CatalogBridge>()),
      transport_(std::move(transport)),
      credentials_(std::move(credentials)),
      account_(std::move(account)),
      attachments_(std::move(attachments)),
      dsh_home_(std::move(dsh_home)) {
  catalog_bridge_->owner = this;
  if (!account_ && transport_ && credentials_) {
    account_ = std::make_shared<account::DeepSeekAccountService>(transport_, credentials_);
  }
  if (!dsh_home_.empty() && transport_) {
    files_service_ = std::make_shared<DsFilesService>(dsh_home_, transport_);
    models_catalog_ = std::make_shared<DsModelsCatalog>(dsh_home_, transport_);
  }

  auto ds_models = defaultDeepSeekModels();
  if (models_catalog_) {
    if (auto cached = models_catalog_->loadCached("https://api.deepseek.com/anthropic")) {
      ds_models = std::move(*cached);
    }
  }
  auto bridge = catalog_bridge_;
  auto on_catalog = [bridge](const std::vector<compat::ModelDefinition>& models) {
    std::scoped_lock lk(bridge->mu);
    if (bridge->owner) bridge->owner->updateDeepSeekCatalogModels(models);
  };

  // 对齐原版 llm-deepseek-account：账号优先计费路由（未登录时自动回退 DEEPSEEK_API_KEY）
  compat::ModelRouteProfile ds_acc;
  ds_acc.provider_id = "deepseek-account";
  ds_acc.display_name = "DeepSeek Account";
  ds_acc.protocol = "deepseek-messages";
  ds_acc.base_url = "https://api.deepseek.com/anthropic";
  ds_acc.api_key_env = "DEEPSEEK_API_KEY";
  ds_acc.thinking_format = "deepseek";
  ds_acc.models = ds_models;
  registerProvider(std::make_shared<HttpLlmProvider>(
      ds_acc, transport_, credentials_, account_, DeepSeekAuthOrder::PreferAccountThenApiKey, RetryPolicy{},
      attachments_, dsh_home_, files_service_, models_catalog_, on_catalog));

  // 对齐原版 llm-deepseek：官方默认走 Anthropic Messages 兼容协议（https://api.deepseek.com/anthropic）
  compat::ModelRouteProfile ds;
  ds.provider_id = "deepseek-official";
  ds.display_name = "DeepSeek";
  ds.protocol = "deepseek-messages";
  ds.base_url = "https://api.deepseek.com/anthropic";
  ds.api_key_env = "DEEPSEEK_API_KEY";
  ds.thinking_format = "deepseek";
  ds.models = std::move(ds_models);
  registerProvider(std::make_shared<HttpLlmProvider>(
      ds, transport_, credentials_, account_, DeepSeekAuthOrder::PreferApiKeyThenAccount, RetryPolicy{},
      attachments_, dsh_home_, files_service_, models_catalog_, on_catalog));
}

ProviderRegistry::~ProviderRegistry() {
  if (catalog_bridge_) {
    std::scoped_lock lk(catalog_bridge_->mu);
    catalog_bridge_->owner = nullptr;
  }
}

bool ProviderRegistry::hasAttachmentStore() const noexcept {
  std::shared_lock lk(mu_);
  return attachments_ != nullptr;
}

void ProviderRegistry::setAttachmentContext(std::shared_ptr<compat::AttachmentStore> attachments,
                                            std::filesystem::path dsh_home) {
  std::shared_ptr<DsModelsCatalog> cat_copy;
  {
    std::unique_lock lk(mu_);
    attachments_ = std::move(attachments);
    dsh_home_ = std::move(dsh_home);
    if (!dsh_home_.empty() && transport_) {
      files_service_ = std::make_shared<DsFilesService>(dsh_home_, transport_);
      models_catalog_ = std::make_shared<DsModelsCatalog>(dsh_home_, transport_);
    }
    cat_copy = models_catalog_;
    for (auto& [pid, prov] : providers_) {
      if (auto* http_prov = dynamic_cast<HttpLlmProvider*>(prov.get())) {
        const bool is_ds = (pid == "deepseek-account" || pid == "deepseek-official");
        http_prov->setAttachmentContext(
            attachments_, dsh_home_, is_ds ? files_service_ : nullptr, is_ds ? models_catalog_ : nullptr);
      }
    }
  }
  if (cat_copy && !deepseek_models_overridden_.load(std::memory_order_acquire)) {
    if (auto cached = cat_copy->loadCached("https://api.deepseek.com/anthropic")) {
      updateDeepSeekCatalogModels(*cached);
    }
  }
}

void ProviderRegistry::setOnCatalogUpdated(std::function<void()> cb) {
  std::unique_lock lk(mu_);
  on_catalog_updated_ = std::move(cb);
}

void ProviderRegistry::updateDeepSeekCatalogModels(const std::vector<compat::ModelDefinition>& models) {
  if (models.empty()) return;
  std::function<void()> notify_cb;
  {
    std::shared_lock lk(mu_);
    if (deepseek_models_overridden_.load(std::memory_order_acquire)) return;
    for (std::string_view pid : {"deepseek-account", "deepseek-official"}) {
      auto it = providers_.find(std::string(pid));
      if (it != providers_.end()) {
        if (auto* http_prov = dynamic_cast<HttpLlmProvider*>(it->second.get())) {
          http_prov->setModels(models);
        }
      }
    }
    notify_cb = on_catalog_updated_;
  }
  if (notify_cb) notify_cb();
}

void ProviderRegistry::registerProvider(std::shared_ptr<ILlmProvider> provider, bool prioritize) {
  if (!provider) return;
  const std::string id = provider->info().id;
  std::unique_lock lk(mu_);
  providers_[id] = std::move(provider);
  auto it = std::find(provider_order_.begin(), provider_order_.end(), id);
  if (it != provider_order_.end()) provider_order_.erase(it);
  if (prioritize) {
    provider_order_.insert(provider_order_.begin(), id);
  } else {
    provider_order_.push_back(id);
  }
}

void ProviderRegistry::unregisterProvider(std::string_view provider_id) {
  std::unique_lock lk(mu_);
  const std::string key(provider_id);
  providers_.erase(key);
  provider_order_.erase(std::remove(provider_order_.begin(), provider_order_.end(), key),
                        provider_order_.end());
}

void ProviderRegistry::loadFromConfig(const compat::NativeUiConfig& cfg) {
  const std::string ds_url =
      cfg.deepseek_base_url.empty() ? "https://api.deepseek.com/anthropic" : cfg.deepseek_base_url;
  deepseek_models_overridden_.store(cfg.deepseek_models_overridden, std::memory_order_release);
  std::shared_ptr<compat::AttachmentStore> cur_att;
  std::filesystem::path cur_home;
  std::shared_ptr<DsFilesService> cur_files;
  std::shared_ptr<DsModelsCatalog> cur_cat;
  {
    std::shared_lock lk(mu_);
    cur_att = attachments_;
    cur_home = dsh_home_;
    cur_files = files_service_;
    cur_cat = models_catalog_;
  }
  auto ds_models = cfg.deepseek_models_overridden ? cfg.deepseek_models : defaultDeepSeekModels();
  if (!cfg.deepseek_models_overridden && cur_cat) {
    if (auto cached = cur_cat->loadCached(ds_url)) {
      ds_models = std::move(*cached);
    }
  }
  const auto ds_retry = RetryPolicy::fromConfig(cfg.deepseek_retry_policy);
  auto bridge = catalog_bridge_;
  auto on_catalog = [bridge](const std::vector<compat::ModelDefinition>& models) {
    std::scoped_lock lk(bridge->mu);
    if (bridge->owner) bridge->owner->updateDeepSeekCatalogModels(models);
  };

  {
    compat::ModelRouteProfile ds_acc;
    ds_acc.provider_id = "deepseek-account";
    ds_acc.display_name = "DeepSeek Account";
    ds_acc.protocol = "deepseek-messages";
    ds_acc.base_url = ds_url;
    ds_acc.api_key_env = "DEEPSEEK_API_KEY";
    ds_acc.thinking_format = "deepseek";
    ds_acc.models_overridden = cfg.deepseek_models_overridden;
    ds_acc.models = ds_models;
    registerProvider(std::make_shared<HttpLlmProvider>(
        ds_acc, transport_, credentials_, account_, DeepSeekAuthOrder::PreferAccountThenApiKey, ds_retry,
        cur_att, cur_home, cur_files, cur_cat, on_catalog));
  }

  {
    compat::ModelRouteProfile ds;
    ds.provider_id = "deepseek-official";
    ds.display_name = "DeepSeek";
    ds.protocol = "deepseek-messages";
    ds.base_url = ds_url;
    ds.api_key_env = "DEEPSEEK_API_KEY";
    ds.thinking_format = "deepseek";
    ds.models_overridden = cfg.deepseek_models_overridden;
    ds.models = ds_models;
    registerProvider(std::make_shared<HttpLlmProvider>(
        ds, transport_, credentials_, account_, DeepSeekAuthOrder::PreferApiKeyThenAccount, ds_retry,
        cur_att, cur_home, cur_files, cur_cat, on_catalog));
  }

  for (auto it = cfg.custom_providers.rbegin(); it != cfg.custom_providers.rend(); ++it) {
    registerProvider(std::make_shared<HttpLlmProvider>(
                         *it, transport_, credentials_, nullptr, DeepSeekAuthOrder::ApiKeyOnly,
                         RetryPolicy::fromConfig(it->retry_policy), cur_att, cur_home),
                     /*prioritize=*/true);
  }
}

std::shared_ptr<ILlmProvider> ProviderRegistry::find(std::string_view provider_id) const {
  std::shared_lock lk(mu_);
  auto it = providers_.find(std::string(provider_id));
  return it == providers_.end() ? nullptr : it->second;
}

std::vector<ProviderInfo> ProviderRegistry::listProviders() const {
  std::shared_lock lk(mu_);
  std::vector<ProviderInfo> out;
  out.reserve(provider_order_.size());
  for (const auto& id : provider_order_) {
    auto it = providers_.find(id);
    if (it != providers_.end()) {
      out.push_back(it->second->info());
    }
  }
  return out;
}

std::optional<compat::ModelDefinition> ProviderRegistry::findModelDefinition(
    std::string_view provider_id, std::string_view model_id) const {
  auto prov = find(provider_id);
  if (!prov) return std::nullopt;
  const auto pi = prov->info();
  for (const auto& m : pi.models) {
    if (m.id == model_id) return m;
  }
  return std::nullopt;
}

bool ProviderRegistry::routeUsesAccountBilling(std::string_view provider_id) const {
  if (!account_) return false;
  auto tok = account_->resolveAccountToken();
  if (!tok || !tok.value().has_value() || tok.value()->empty()) return false;
  if (provider_id == "deepseek-account") return true;
  if (provider_id == "deepseek-official") {
    if (!credentials_) return true;
    auto key = credentials_->resolve("DEEPSEEK_API_KEY");
    return !key || !key.value().has_value() || key.value()->secret.empty();
  }
  return false;
}

}  // namespace dsh::llm
