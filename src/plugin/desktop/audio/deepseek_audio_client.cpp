#include "plugin/desktop/audio/deepseek_audio_client.h"

#include "account/client_identity.h"
#include "account/deepseek_account.h"
#include "account/deepseek_auth_api.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "net/url.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace dsh::plugin::audio {

namespace {

constexpr std::string_view kOfficialBaseUrl = "https://api.deepseek.com";
constexpr std::string_view kDeepSeekApiKeyRef = "DEEPSEEK_API_KEY";
constexpr std::string_view kAsrPath = "/v1/tools/asr";
constexpr std::string_view kTtsPath = "/v1/tools/tts";
constexpr size_t kAsrMaxRequestBytes = 8u * 1024u * 1024u;
constexpr size_t kAsrMaxResponseBytes = 64u * 1024u;
constexpr size_t kTtsErrorBodyLimit = 16u * 1024u;
constexpr size_t kDiagnosticMsgLimit = 200u;
constexpr int64_t kAsrTimeoutMs = 30'000;
constexpr int64_t kTtsIdleTimeoutMs = 30'000;

std::string trimWhitespace(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

bool startsWithIgnoreCase(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(text[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

// 提取 URL 的 origin（scheme://host[:port]），用于拼接 /v1/tools/* 绝对路径
std::string extractOrigin(std::string_view raw_url) {
  auto parsed = net::parseHttpUrl(raw_url);
  if (!parsed) return std::string(kOfficialBaseUrl);
  const auto& u = parsed.value();
  const bool need_brackets = (u.host.find(':') != std::string::npos);
  std::string origin = u.scheme + "://" + (need_brackets ? ("[" + u.host + "]") : u.host);
  const uint16_t default_port = u.is_https ? 443 : 80;
  if (u.port != default_port) {
    origin.push_back(':');
    origin.append(std::to_string(u.port));
  }
  return origin;
}

// 校验 HTTP 请求头值不含控制字符或换行，防止非法 API Key 构造畸形请求头
bool isValidHeaderSecret(std::string_view s) noexcept {
  if (s.empty()) return false;
  for (unsigned char c : s) {
    if (c < 0x21 || c == 0x7F) return false;
  }
  return true;
}

// 从服务返回的 JSON 错误体中提取简短 error.message（过滤非 JSON 网关页并限长）
std::string extractServiceErrorMessage(std::string_view raw_body) {
  try {
    auto j = nlohmann::json::parse(raw_body);
    if (j.is_object() && j.contains("error") && j["error"].is_object()) {
      const auto& err = j["error"];
      if (err.contains("message") && err["message"].is_string()) {
        return utf::capUtf8Prefix(err["message"].get<std::string>(), kDiagnosticMsgLimit);
      }
    }
  } catch (...) {
  }
  return {};
}

void attachAuthHeaders(net::HttpRequest& req, const DeepSeekAudioAuth& auth) {
  if (auth.using_account) {
    req.headers.emplace_back(std::string(account::kAccountTokenHeader), auth.bearer_token);
    for (auto& kv : account::clientIdentityHeaders(true)) {
      req.headers.push_back(std::move(kv));
    }
  } else {
    req.headers.emplace_back("Authorization", "Bearer " + auth.bearer_token);
  }
  req.headers.emplace_back("User-Agent", net::defaultUserAgent());
}

void handleUnauthorizedAccount(const DeepSeekAudioDeps& deps, const DeepSeekAudioAuth& auth) {
  if (!auth.using_account) return;
  if (deps.providers && deps.providers->accountService()) {
    deps.providers->accountService()->invalidateIfTokenMatches(auth.bearer_token);
  }
}

bool isTimeoutErrorCode(std::string_view code) {
  return code.find("TIMEOUT") != std::string_view::npos || code == "timeout";
}

}  // namespace

DeepSeekAudioAuth probeDeepSeekAudioAuth(const DeepSeekAudioDeps& deps) {
  DeepSeekAudioAuth out;
  out.base_url = std::string(kOfficialBaseUrl);

  // 1) 探测账号登录态（优先采用账号所属推理端 origin）
  std::string account_token;
  std::string account_origin = std::string(kOfficialBaseUrl);
  const auto acct_svc = deps.providers ? deps.providers->accountService() : nullptr;
  if (acct_svc) {
    account_origin = extractOrigin(acct_svc->inferenceOrigin());
    if (auto tok = acct_svc->resolveAccountToken();
        tok && tok.value().has_value() && !tok.value()->empty()) {
      account_token = std::string(tok.value()->expose());
    }
  } else if (deps.creds) {
    if (const char* env_base = std::getenv("DEEPSEEK_BASE_URL"); env_base && *env_base) {
      account_origin = extractOrigin(trimWhitespace(env_base));
    }
    if (auto rec = deps.creds->readGrantRecord(account::kAccountGrantKey);
        rec && rec.value().has_value()) {
      if (auto it = rec.value()->find("token"); it != rec.value()->end() && !it->second.empty()) {
        account_token = it->second;
      }
    }
  }
  out.has_account = !account_token.empty();

  // 2) 探测 DEEPSEEK_API_KEY
  std::string api_key;
  if (deps.creds) {
    if (auto res = deps.creds->resolve(kDeepSeekApiKeyRef);
        res && res.value().has_value() && !res.value()->secret.empty()) {
      api_key = trimWhitespace(res.value()->secret.expose());
    }
  }
  out.has_api_key = !api_key.empty();

  // 3) 鉴权优先级：已登录 DeepSeek 账号优先，其次回退 DEEPSEEK_API_KEY
  if (out.has_account) {
    out.using_account = true;
    out.base_url = std::move(account_origin);
    out.bearer_token = std::move(account_token);
  } else if (out.has_api_key) {
    out.using_account = false;
    out.base_url = std::string(kOfficialBaseUrl);
    out.bearer_token = std::move(api_key);
  }
  return out;
}

DeepSeekAudioAuth probeDeepSeekAudioAuth(const PluginContext& ctx) {
  return probeDeepSeekAudioAuth(DeepSeekAudioDeps{
      ctx.httpPtr(), ctx.credentialStorePtr(), ctx.providersPtr()});
}

Result<std::string> transcribeViaDeepSeekAsr(
    const DeepSeekAudioDeps& deps,
    const DeepSeekAudioAuth& auth,
    std::span<const uint8_t> wav_bytes,
    std::string_view /*language*/,
    std::stop_token stop) {
  if (!auth.ready()) {
    return Error::make(ErrorDomain::Credential, "sign-in-required",
                       "请先登录 DeepSeek 账号或配置 DEEPSEEK_API_KEY");
  }
  if (!auth.using_account && !isValidHeaderSecret(auth.bearer_token)) {
    return Error::make(ErrorDomain::Credential, "api-key-invalid",
                       "DEEPSEEK_API_KEY 格式无效，无法用于 HTTP 鉴权头");
  }
  if (!deps.http) {
    return Error::make(ErrorDomain::Network, "service-unavailable", "HTTP 传输组件不可用");
  }
  if (wav_bytes.empty() || wav_bytes.size() > kAsrMaxRequestBytes) {
    return Error::make(ErrorDomain::Format, "invalid-audio",
                       "录音音频为空或超过 8 MiB 上限");
  }

  // 构造单字段 multipart/form-data 请求体
  const std::string boundary = "dsh-speech-" + crypto::randomUuidV4();
  std::string body;
  body.reserve(wav_bytes.size() + 256);
  body += "--" + boundary +
          "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"recording.wav\"\r\n"
          "Content-Type: audio/wav\r\n\r\n";
  body.append(reinterpret_cast<const char*>(wav_bytes.data()), wav_bytes.size());
  body += "\r\n--" + boundary + "--\r\n";

  net::HttpRequest req;
  req.method = "POST";
  req.url = extractOrigin(auth.base_url) + std::string(kAsrPath);
  req.allow_redirects = false;
  req.idle_timeout_ms = kAsrTimeoutMs;
  req.total_timeout_ms = kAsrTimeoutMs + 15'000;
  attachAuthHeaders(req, auth);
  req.headers.emplace_back("Content-Type", "multipart/form-data; boundary=" + boundary);
  req.body = std::move(body);

  auto res = deps.http->sendBuffered(req, stop, kAsrMaxResponseBytes);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "cancelled", "语音识别已取消");
  }
  if (!res) {
    return Error::make(ErrorDomain::Network, "network-error",
                       "DeepSeek ASR 请求失败: " + res.error().message, true);
  }

  const int status = res.value().first.status_code;
  const std::string& resp_body = res.value().second;
  if (status == 401) {
    handleUnauthorizedAccount(deps, auth);
    if (auth.using_account) {
      return Error::make(ErrorDomain::Credential, "sign-in-required",
                         "DeepSeek 账号登录已失效，请重新登录");
    }
    return Error::make(ErrorDomain::Credential, "api-key-invalid",
                       "DEEPSEEK_API_KEY 被服务端拒绝（HTTP 401）");
  }

  if (status == 200) {
    try {
      auto j = nlohmann::json::parse(resp_body);
      if (j.is_object() && j.contains("text") && j["text"].is_string()) {
        std::string text = trimWhitespace(j["text"].get<std::string>());
        if (text.empty()) {
          return Error::make(ErrorDomain::Format, "empty-transcript", "未识别到有效语音内容");
        }
        return text;
      }
    } catch (...) {
    }
    return Error::make(ErrorDomain::Network, "service-unavailable",
                       "DeepSeek ASR 返回了无效的响应格式");
  }

  const std::string detail = extractServiceErrorMessage(resp_body);
  const std::string suffix = detail.empty() ? "" : (": " + detail);
  if (status == 402) {
    return Error::make(ErrorDomain::Credential, "quota-exceeded",
                       "DeepSeek 余额不足或额度已用尽（HTTP 402）" + suffix);
  }
  if (status == 429 || status == 503) {
    return Error::make(ErrorDomain::Network, "rate-limited",
                       "语音识别请求过于频繁或服务繁忙（HTTP " + std::to_string(status) + "）" + suffix, true);
  }
  if (status == 400 || status == 413) {
    return Error::make(ErrorDomain::Format, "invalid-audio",
                       "音频格式或时长不被接受（HTTP " + std::to_string(status) + "）" + suffix);
  }
  if (status == 408 || status == 504) {
    return Error::make(ErrorDomain::Network, "network-error",
                       "语音识别超时（HTTP " + std::to_string(status) + "）" + suffix, true);
  }
  return Error::make(ErrorDomain::Network, "service-unavailable",
                     "DeepSeek ASR 服务暂不可用（HTTP " + std::to_string(status) + "）" + suffix, true);
}

Result<void> synthesizeViaDeepSeekTts(
    const DeepSeekAudioDeps& deps,
    const DeepSeekAudioAuth& auth,
    std::string_view text,
    std::string_view voice,
    PcmChunkCallback on_pcm_chunk,
    std::stop_token stop) {
  if (!auth.ready()) {
    return Error::make(ErrorDomain::Credential, "sign-in-required",
                       "请先登录 DeepSeek 账号或配置 DEEPSEEK_API_KEY");
  }
  if (!auth.using_account && !isValidHeaderSecret(auth.bearer_token)) {
    return Error::make(ErrorDomain::Credential, "api-key-invalid",
                       "DEEPSEEK_API_KEY 格式无效，无法用于 HTTP 鉴权头");
  }
  if (!deps.http) {
    return Error::make(ErrorDomain::Network, "service-unavailable", "HTTP 传输组件不可用");
  }
  if (text.empty()) {
    return Error::make(ErrorDomain::Format, "text-rejected", "待合成文本为空");
  }

  const std::string voice_id = voice.empty() ? std::string("stella") : std::string(voice);
  nlohmann::json payload = {
      {"text", std::string(text)},
      {"voice_id", voice_id},
      {"format", "pcm"},
      {"filter_markdown", false},
  };

  int status_code = 0;
  bool is_audio_stream = false;
  bool aborted_by_consumer = false;
  size_t received_audio_bytes = 0;
  std::string err_body;
  bool has_carry_byte = false;
  uint8_t carry_byte = 0;
  std::vector<uint8_t> aligned_buf;

  net::HttpRequest req;
  req.method = "POST";
  req.url = extractOrigin(auth.base_url) + std::string(kTtsPath);
  req.allow_redirects = false;
  req.idle_timeout_ms = kTtsIdleTimeoutMs;  // 30s 空闲超时看门狗
  attachAuthHeaders(req, auth);
  req.headers.emplace_back("Content-Type", "application/json");
  req.body = payload.dump();

  // 响应头到达时即判定流式音频或错误 JSON（200 且非 application/json 视为原始 24kHz PCM 流）
  req.on_headers = [&](const net::HttpResponseMeta& meta) {
    status_code = meta.status_code;
    const std::string ct = meta.headerValue("content-type");
    is_audio_stream = (status_code == 200 && !startsWithIgnoreCase(ct, "application/json"));
  };

  auto res = deps.http->sendStream(
      req,
      [&](std::string_view chunk) -> bool {
        if (stop.stop_requested()) return false;
        if (status_code == 401) return false;
        if (!is_audio_stream) {
          if (err_body.size() < kTtsErrorBodyLimit) {
            const size_t take = std::min(chunk.size(), kTtsErrorBodyLimit - err_body.size());
            err_body.append(chunk.data(), take);
          }
          return err_body.size() < kTtsErrorBodyLimit;
        }
        if (chunk.empty()) return true;
        received_audio_bytes += chunk.size();

        // 保证每次回调交付完整 16-bit PCM 采样点（偶数长度字节）
        const auto* raw = reinterpret_cast<const uint8_t*>(chunk.data());
        size_t len = chunk.size();
        if (!has_carry_byte && (len & 1u) == 0u) {
          if (on_pcm_chunk && !on_pcm_chunk(std::span<const uint8_t>(raw, len))) {
            aborted_by_consumer = true;
            return false;
          }
          return true;
        }
        aligned_buf.clear();
        aligned_buf.reserve(len + (has_carry_byte ? 1u : 0u));
        if (has_carry_byte) {
          aligned_buf.push_back(carry_byte);
          has_carry_byte = false;
        }
        aligned_buf.insert(aligned_buf.end(), raw, raw + len);
        if ((aligned_buf.size() & 1u) != 0u) {
          carry_byte = aligned_buf.back();
          aligned_buf.pop_back();
          has_carry_byte = true;
        }
        if (!aligned_buf.empty() && on_pcm_chunk &&
            !on_pcm_chunk(std::span<const uint8_t>(aligned_buf.data(), aligned_buf.size()))) {
          aborted_by_consumer = true;
          return false;
        }
        return true;
      },
      stop);

  if (stop.stop_requested() || aborted_by_consumer) {
    return Error::make(ErrorDomain::Cancelled, "cancelled", "语音合成已取消");
  }
  if (!res) {
    if (isTimeoutErrorCode(res.error().code)) {
      return Error::make(ErrorDomain::Network, "timeout",
                         "语音合成等待音频流超时（30s 无数据到达）", true);
    }
    if (received_audio_bytes > 0) {
      return Error::make(ErrorDomain::Network, "service-error",
                         "语音合成音频流意外中断: " + res.error().message, true);
    }
    return Error::make(ErrorDomain::Network, "service-unavailable",
                       "DeepSeek TTS 请求失败: " + res.error().message, true);
  }

  if (status_code == 0) status_code = res.value().status_code;
  if (status_code == 401) {
    handleUnauthorizedAccount(deps, auth);
    if (auth.using_account) {
      return Error::make(ErrorDomain::Credential, "sign-in-required",
                         "DeepSeek 账号登录已失效，请重新登录");
    }
    return Error::make(ErrorDomain::Credential, "api-key-invalid",
                       "DEEPSEEK_API_KEY 被服务端拒绝（HTTP 401）");
  }

  if (is_audio_stream) {
    if (received_audio_bytes == 0) {
      return Error::make(ErrorDomain::Network, "service-error",
                         "DeepSeek TTS 未返回有效音频数据", true);
    }
    return Result<void>::success();
  }

  const std::string detail = extractServiceErrorMessage(err_body);
  const std::string suffix = detail.empty() ? "" : (": " + detail);
  if (status_code == 400 || status_code == 413) {
    return Error::make(ErrorDomain::Format, "text-rejected",
                       "朗读文本被服务端拒绝（HTTP " + std::to_string(status_code) + "）" + suffix);
  }
  if (status_code == 402) {
    return Error::make(ErrorDomain::Credential, "quota-exceeded",
                       "DeepSeek 余额不足或额度已用尽（HTTP 402）" + suffix);
  }
  if (status_code == 404) {
    return Error::make(ErrorDomain::Network, "service-unavailable",
                       "DeepSeek TTS 服务暂不可用（HTTP 404）" + suffix, true);
  }
  if (status_code == 408 || status_code == 504) {
    return Error::make(ErrorDomain::Network, "timeout",
                       "DeepSeek TTS 响应超时（HTTP " + std::to_string(status_code) + "）" + suffix, true);
  }
  if (status_code == 429 || status_code == 503) {
    return Error::make(ErrorDomain::Network, "rate-limited",
                       "语音合成请求过于频繁或服务繁忙（HTTP " + std::to_string(status_code) + "）" + suffix, true);
  }
  return Error::make(ErrorDomain::Network, "service-error",
                     "DeepSeek TTS 合成失败（HTTP " + std::to_string(status_code) + "）" + suffix, true);
}

}  // namespace dsh::plugin::audio
