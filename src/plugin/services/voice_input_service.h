#pragma once

#include "base/result.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace dsh::plugin {

// 原生麦克风语音采集与转写服务契约（由桌面硬件扩展实现）
class VoiceInputService {
public:
  virtual ~VoiceInputService() = default;
  virtual bool isRecording() const noexcept = 0;
  virtual bool isTranscribing() const noexcept = 0;
  virtual float currentInputLevel() const noexcept = 0;
  virtual std::string lastError() const = 0;
  virtual std::vector<std::pair<int, std::wstring>> listInputDevices() const = 0;
  virtual Result<void> startRecording() = 0;
  virtual void cancelRecording() = 0;
  virtual void stopAndTranscribeAsync(std::function<void(Result<std::string>)> on_done) = 0;
  virtual void setUiNotify(std::function<void()> cb) = 0;
};

}  // namespace dsh::plugin
