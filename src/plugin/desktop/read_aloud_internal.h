#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::read_aloud_detail {

// 剩余未播音频 < 15s 时拉取下一段
inline constexpr double kDispatchBelowSeconds = 15.0;

inline constexpr std::string_view kSampleTextZh = "你好，这是语音朗读的试听。";
inline constexpr std::string_view kSampleTextEn = "Hello, this is how read aloud sounds.";

std::string normalizeVoice(std::string_view raw);
std::string extractSpeechText(std::string_view markdown);
std::vector<std::string> splitIntoSpeechSegments(std::string_view text);
bool isRecoverableTtsError(std::string_view code) noexcept;

}  // namespace dsh::plugin::read_aloud_detail
