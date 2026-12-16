#pragma once

#include "base/result.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace dsh::plugin {

enum class ReadAloudPhase : uint8_t {
  Idle = 0,
  Loading = 1,
  Playing = 2,
  Error = 3,
};

// 朗读服务实时运行状态（驱动助手消息三态按钮、错误 Toast 与配置页试听波形）
struct ReadAloudSnapshot {
  ReadAloudPhase phase = ReadAloudPhase::Idle;
  std::string session_id;
  std::string message_id;
  std::string voice = "stella";  // "stella"（海星·女声）| "tide"（暗潮·男声）
  bool sampling = false;
  bool ready = false;
  bool has_account = false;
  bool has_api_key = false;
  int current_segment = 0;
  int total_segments = 0;
  std::string error_code;
  std::string error_message;
};

// 原生云端语音朗读服务契约（基于 DeepSeek TTS 24kHz PCM 流 + 30s 按需分段播放）
class ReadAloudService {
public:
  virtual ~ReadAloudService() = default;
  virtual ReadAloudSnapshot snapshot() const = 0;
  // 点击助手消息朗读按钮：同消息播放中则停止，失败后再次点击从断点续播，否则开始新朗读
  virtual void toggleReadMessage(std::string_view session_id,
                                 std::string_view message_id,
                                 std::string_view markdown_text) = 0;
  // 在配置卡片试听指定音色（再次点击停止试听）
  virtual void toggleVoiceSample(std::string_view voice, bool english_ui) = 0;
  virtual void stop() = 0;
  // 会话切换时自动停止正在播放的旧会话朗读并清理进度
  virtual void onSessionChanged(std::string_view active_session_id) = 0;
  virtual void setUiNotify(std::function<void()> cb) = 0;
};

}  // namespace dsh::plugin
