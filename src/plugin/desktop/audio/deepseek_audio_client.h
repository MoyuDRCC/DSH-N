#pragma once

#include "base/result.h"
#include "compat/credentials.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/plugin_context.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::plugin::audio {

// DeepSeek 云端音频接口依赖集合（供语音输入与语音朗读插件复用）
struct DeepSeekAudioDeps {
  std::shared_ptr<net::IHttpTransport> http;
  std::shared_ptr<compat::CredentialStore> creds;
  std::shared_ptr<llm::ProviderRegistry> providers;
};

// DeepSeek 音频凭据探测结果（优先账号登录态，其次 DEEPSEEK_API_KEY）
struct DeepSeekAudioAuth {
  bool has_account = false;
  bool has_api_key = false;
  bool using_account = false;
  std::string base_url = "https://api.deepseek.com";
  std::string bearer_token;

  bool ready() const noexcept { return !bearer_token.empty(); }
};

using PcmChunkCallback = std::function<bool(std::span<const uint8_t> pcm_chunk)>;

inline constexpr uint32_t kDeepSeekTtsSampleRateHz = 24000;
inline constexpr uint32_t kDeepSeekTtsChannels = 1;
inline constexpr uint32_t kDeepSeekTtsBitsPerSample = 16;

// 探测当前可用的 DeepSeek 音频凭据（账号 Token 优先于 DEEPSEEK_API_KEY）
DeepSeekAudioAuth probeDeepSeekAudioAuth(const DeepSeekAudioDeps& deps);
DeepSeekAudioAuth probeDeepSeekAudioAuth(const PluginContext& ctx);

// 调用 DeepSeek /v1/tools/asr 将 16kHz 单声道 WAV 转写为文本
Result<std::string> transcribeViaDeepSeekAsr(
    const DeepSeekAudioDeps& deps,
    const DeepSeekAudioAuth& auth,
    std::span<const uint8_t> wav_bytes,
    std::string_view language,
    std::stop_token stop);

// 调用 DeepSeek /v1/tools/tts 流式合成 24kHz 16-bit 单声道 PCM 音频（30s 空闲超时）
Result<void> synthesizeViaDeepSeekTts(
    const DeepSeekAudioDeps& deps,
    const DeepSeekAudioAuth& auth,
    std::string_view text,
    std::string_view voice,
    PcmChunkCallback on_pcm_chunk,
    std::stop_token stop);

}  // namespace dsh::plugin::audio
