#pragma once

#include "base/result.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#  include <mmsystem.h>
#endif

namespace dsh::plugin::audio {

// 24kHz 16-bit 单声道流式 PCM 播放器（Windows 基于 WinMM waveOut，非 Windows 保留编译桩）
class PcmAudioPlayer {
public:
  static constexpr uint32_t kSampleRateHz = 24000;
  static constexpr uint16_t kChannels = 1;
  static constexpr uint16_t kBitsPerSample = 16;
  static constexpr uint32_t kBytesPerSecond = kSampleRateHz * kChannels * (kBitsPerSample / 8);

  PcmAudioPlayer();
  ~PcmAudioPlayer();

  PcmAudioPlayer(const PcmAudioPlayer&) = delete;
  PcmAudioPlayer& operator=(const PcmAudioPlayer&) = delete;

  // 注册低水位（剩余未播时长低于阈值）与播放全部排空通知回调
  void setCallbacks(double low_watermark_sec,
                    std::function<void()> on_low_watermark,
                    std::function<void()> on_drained);

  // 开启新一轮播放代次，返回单调递增的 gen（自动失效旧代未播数据与 EOS）
  uint64_t beginSession();

  // 追加 16-bit LE 单声道 24kHz PCM 字节块（仅 gen 匹配当前代次时按 200ms 切片入队）
  Result<void> enqueuePcm(uint64_t gen, std::span<const uint8_t> pcm_bytes);

  // 标记本轮音频流已无更多数据（仅 gen 匹配当前代次时生效），待队列全部播完后触发结束通知
  void markEndOfStream(uint64_t gen);

  // 立即静音中断播放、递增代次并唤醒全部等待线程与回收线程（指定 expected_gen 时仅中止匹配代次）
  void stopImmediate(uint64_t expected_gen = 0);

  // 返回当前已入队但尚未播放完毕的估算音频时长（秒）
  double queuedSeconds() const;

  // 当前是否存在正在播放或排队待播的音频
  bool isPlaying() const noexcept;

  // 阻塞等待直至剩余缓冲不高于 threshold_sec 秒、播放器停止、代次变更或 stop 触发
  bool waitForQueuedBelow(double threshold_sec, std::stop_token stop, uint64_t expected_gen = 0);

  // 阻塞等待直至队列全部播放完毕、播放器停止、代次变更或 stop 触发
  void waitForDrain(std::stop_token stop, uint64_t expected_gen = 0);

private:
#if defined(_WIN32)
  struct ChunkNode {
    uint64_t gen = 0;
    std::vector<uint8_t> data;
    WAVEHDR hdr{};
  };

  void reclaimLoop();
  Result<void> ensureDeviceOpenLocked();
  Result<void> submitChunkLocked(uint64_t gen, const uint8_t* ptr, size_t len);

  HWAVEOUT hwo_ = nullptr;
  HANDLE wave_event_ = nullptr;
  std::thread reclaim_thread_;
  std::deque<std::unique_ptr<ChunkNode>> in_flight_;
  bool has_carry_byte_ = false;
  uint8_t carry_byte_ = 0;
#endif

  mutable std::mutex op_mu_;     // 串行化 WinMM 设备操作及 in_flight_ 所有权（加锁顺序：op_mu_ -> state_mu_）
  mutable std::mutex state_mu_;  // 保护代次、缓冲计数与播放状态
  std::condition_variable_any cv_;

  uint64_t current_gen_ = 0;
  size_t queued_bytes_ = 0;
  size_t in_flight_count_ = 0;
  size_t total_in_flight_ = 0;
  bool eos_ = false;
  bool stopping_ = false;
  bool shutdown_ = false;
  bool low_watermark_armed_ = false;
  std::atomic<bool> playing_{false};

  double low_watermark_sec_ = 15.0;
  std::function<void()> on_low_watermark_;
  std::function<void()> on_drained_;
};

}  // namespace dsh::plugin::audio
