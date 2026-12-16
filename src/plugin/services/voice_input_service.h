#pragma once

#include "base/result.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace dsh::plugin {

// 语音识别引擎当前就绪态与凭据摘要
struct VoiceEngineStatus {
  std::string configured_provider = "deepseek-asr";  // "deepseek-asr" | "custom-http"
  bool ready = false;
  bool has_account = false;
  bool has_api_key = false;
  std::string error_code;
};

// 原生麦克风语音采集与转写服务契约（由桌面硬件扩展实现）
class VoiceInputService {
public:
  virtual ~VoiceInputService() = default;
  virtual bool isRecording() const noexcept = 0;
  virtual bool isTranscribing() const noexcept = 0;
  virtual bool isPreviewingLevel() const noexcept = 0;
  virtual bool reachedDurationCap() const noexcept = 0;
  virtual float currentInputLevel() const noexcept = 0;
  virtual std::string lastError() const = 0;
  virtual std::string lastErrorCode() const = 0;
  virtual VoiceEngineStatus engineStatus() const = 0;
  virtual std::vector<std::pair<int, std::wstring>> listInputDevices() const = 0;
  virtual Result<void> startLevelPreview() = 0;
  virtual void stopLevelPreview() = 0;
  virtual Result<void> startRecording() = 0;
  virtual void cancelRecording() = 0;
  virtual void stopAndTranscribeAsync(std::function<void(Result<std::string>)> on_done) = 0;
  virtual void setUiNotify(std::function<void()> cb) = 0;
};

}  // namespace dsh::plugin
