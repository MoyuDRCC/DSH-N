#include "plugin/desktop/audio/pcm_audio_player.h"

#include <algorithm>
#include <cstring>

namespace dsh::plugin::audio {

namespace {

// 每 200ms 切片为一个 WAVEHDR（24kHz * 0.2s * 2B = 9600B），保证 queuedSeconds 与低水位通知及时准确
constexpr size_t kSliceBytes = (PcmAudioPlayer::kBytesPerSecond / 5) & ~size_t{1};

}  // namespace

PcmAudioPlayer::PcmAudioPlayer() = default;

PcmAudioPlayer::~PcmAudioPlayer() {
  {
    std::scoped_lock slk(state_mu_);
    ++current_gen_;
    stopping_ = true;
    shutdown_ = true;
    eos_ = false;
    low_watermark_armed_ = false;
    queued_bytes_ = 0;
    in_flight_count_ = 0;
    playing_.store(false, std::memory_order_release);
  }
  cv_.notify_all();

#if defined(_WIN32)
  {
    std::scoped_lock olk(op_mu_);
    has_carry_byte_ = false;
    carry_byte_ = 0;
    if (hwo_) waveOutReset(hwo_);
    if (wave_event_) SetEvent(wave_event_);
  }
  if (reclaim_thread_.joinable()) {
    reclaim_thread_.join();
  }
  {
    std::scoped_lock olk(op_mu_);
    if (hwo_) {
      for (auto& node : in_flight_) {
        if (node->hdr.dwFlags & WHDR_PREPARED) {
          waveOutUnprepareHeader(hwo_, &node->hdr, sizeof(WAVEHDR));
        }
      }
      in_flight_.clear();
      waveOutClose(hwo_);
      hwo_ = nullptr;
    }
    if (wave_event_) {
      CloseHandle(wave_event_);
      wave_event_ = nullptr;
    }
  }
#endif
}

void PcmAudioPlayer::setCallbacks(double low_watermark_sec,
                                  std::function<void()> on_low_watermark,
                                  std::function<void()> on_drained) {
  std::scoped_lock lk(state_mu_);
  low_watermark_sec_ = std::max(0.0, low_watermark_sec);
  on_low_watermark_ = std::move(on_low_watermark);
  on_drained_ = std::move(on_drained);
}

uint64_t PcmAudioPlayer::beginSession() {
  uint64_t next_gen = 0;
  {
    std::scoped_lock olk(op_mu_);
#if defined(_WIN32)
    has_carry_byte_ = false;
    carry_byte_ = 0;
    const bool need_reset = (hwo_ != nullptr && !in_flight_.empty());
#endif
    {
      std::scoped_lock slk(state_mu_);
      if (shutdown_) return 0;
      next_gen = ++current_gen_;
      stopping_ = false;
      eos_ = false;
      low_watermark_armed_ = false;
      queued_bytes_ = 0;
      in_flight_count_ = 0;
      playing_.store(false, std::memory_order_release);
    }
#if defined(_WIN32)
    if (need_reset) {
      waveOutReset(hwo_);
      if (wave_event_) SetEvent(wave_event_);
    }
#endif
  }
  cv_.notify_all();
  return next_gen;
}

double PcmAudioPlayer::queuedSeconds() const {
  std::scoped_lock lk(state_mu_);
  return static_cast<double>(queued_bytes_) / static_cast<double>(kBytesPerSecond);
}

bool PcmAudioPlayer::isPlaying() const noexcept {
  return playing_.load(std::memory_order_acquire);
}

bool PcmAudioPlayer::waitForQueuedBelow(double threshold_sec, std::stop_token stop, uint64_t expected_gen) {
  const size_t threshold_bytes =
      threshold_sec <= 0.0 ? 0u : static_cast<size_t>(threshold_sec * static_cast<double>(kBytesPerSecond));
  std::unique_lock lk(state_mu_);
  const uint64_t watch_gen = (expected_gen != 0) ? expected_gen : current_gen_;
  return cv_.wait(lk, stop, [&]() {
    return stopping_ || shutdown_ || current_gen_ != watch_gen || queued_bytes_ <= threshold_bytes;
  });
}

void PcmAudioPlayer::waitForDrain(std::stop_token stop, uint64_t expected_gen) {
  std::unique_lock lk(state_mu_);
  const uint64_t watch_gen = (expected_gen != 0) ? expected_gen : current_gen_;
  cv_.wait(lk, stop, [&]() {
    return stopping_ || shutdown_ || current_gen_ != watch_gen ||
           (in_flight_count_ == 0 && queued_bytes_ == 0);
  });
}

#if defined(_WIN32)

// 专用回收线程：等待 WinMM CALLBACK_EVENT 信号后在锁内摘除已完成缓冲并安全 unprepare/释放
void PcmAudioPlayer::reclaimLoop() {
  DWORD wait_ms = INFINITE;
  int shutdown_empty_polls = 0;

  while (true) {
    const DWORD rc = WaitForSingleObject(wave_event_, wait_ms);
    if (rc != WAIT_OBJECT_0 && rc != WAIT_TIMEOUT) break;

    std::function<void()> low_cb;
    std::function<void()> drained_cb;
    bool notify_waiters = false;
    bool should_exit = false;
    bool need_poll = false;

    {
      std::scoped_lock olk(op_mu_);
      struct Reclaimed {
        uint64_t gen;
        size_t bytes;
      };
      std::vector<Reclaimed> reclaimed;
      auto it = in_flight_.begin();
      while (it != in_flight_.end()) {
        if (((*it)->hdr.dwFlags & WHDR_DONE) != 0) {
          auto node = std::move(*it);
          it = in_flight_.erase(it);
          reclaimed.push_back({node->gen, node->data.size()});
          if (hwo_ && (node->hdr.dwFlags & WHDR_PREPARED)) {
            waveOutUnprepareHeader(hwo_, &node->hdr, sizeof(WAVEHDR));
          }
        } else {
          ++it;
        }
      }

      {
        std::scoped_lock slk(state_mu_);
        if (!reclaimed.empty()) {
          notify_waiters = true;
          for (const auto& r : reclaimed) {
            if (total_in_flight_ > 0) --total_in_flight_;
            if (r.gen == current_gen_) {
              queued_bytes_ = (queued_bytes_ > r.bytes) ? (queued_bytes_ - r.bytes) : 0u;
              if (in_flight_count_ > 0) --in_flight_count_;
            }
          }
        }
        if (in_flight_.empty()) {
          total_in_flight_ = 0;
        }
        if (!stopping_ && !shutdown_) {
          const double remaining = static_cast<double>(queued_bytes_) / static_cast<double>(kBytesPerSecond);
          if (low_watermark_armed_ && !eos_ && remaining < low_watermark_sec_) {
            low_watermark_armed_ = false;
            low_cb = on_low_watermark_;
          }
          if (eos_ && in_flight_count_ == 0 && playing_.exchange(false, std::memory_order_acq_rel)) {
            drained_cb = on_drained_;
          }
        }
        if (shutdown_) {
          if (in_flight_.empty()) {
            should_exit = true;
          } else if (reclaimed.empty() && ++shutdown_empty_polls >= 50) {
            should_exit = true;
          } else {
            if (!reclaimed.empty()) shutdown_empty_polls = 0;
            need_poll = true;
          }
        } else {
          shutdown_empty_polls = 0;
          need_poll = stopping_ && !in_flight_.empty();
        }
      }
    }

    if (notify_waiters || should_exit) cv_.notify_all();
    if (low_cb) low_cb();
    if (drained_cb) drained_cb();
    if (should_exit) break;
    wait_ms = need_poll ? 10u : INFINITE;
  }
}

Result<void> PcmAudioPlayer::ensureDeviceOpenLocked() {
  if (hwo_) return Result<void>::success();
  if (!wave_event_) {
    wave_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wave_event_) {
      return Error::make(ErrorDomain::Io, "AUDIO_OUT_EVENT_FAILED", "无法创建音频输出通知事件");
    }
  }
  WAVEFORMATEX fmt{};
  fmt.wFormatTag = WAVE_FORMAT_PCM;
  fmt.nChannels = kChannels;
  fmt.nSamplesPerSec = kSampleRateHz;
  fmt.wBitsPerSample = kBitsPerSample;
  fmt.nBlockAlign = static_cast<WORD>(kChannels * (kBitsPerSample / 8));
  fmt.nAvgBytesPerSec = kBytesPerSecond;

  MMRESULT mr = waveOutOpen(&hwo_, WAVE_MAPPER, &fmt,
                            reinterpret_cast<DWORD_PTR>(wave_event_),
                            0,
                            CALLBACK_EVENT);
  if (mr != MMSYSERR_NOERROR || !hwo_) {
    hwo_ = nullptr;
    return Error::make(ErrorDomain::Io, "AUDIO_OUT_OPEN_FAILED", "无法打开 Windows 音频输出设备");
  }
  if (!reclaim_thread_.joinable()) {
    reclaim_thread_ = std::thread([this]() { reclaimLoop(); });
  }
  return Result<void>::success();
}

Result<void> PcmAudioPlayer::submitChunkLocked(uint64_t gen, const uint8_t* ptr, size_t len) {
  auto node = std::make_unique<ChunkNode>();
  node->gen = gen;
  node->data.assign(ptr, ptr + len);
  node->hdr.lpData = reinterpret_cast<LPSTR>(node->data.data());
  node->hdr.dwBufferLength = static_cast<DWORD>(node->data.size());

  if (waveOutPrepareHeader(hwo_, &node->hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
    return Error::make(ErrorDomain::Io, "AUDIO_OUT_PREPARE_FAILED", "音频输出缓冲准备失败");
  }

  bool stale = false;
  {
    std::scoped_lock lk(state_mu_);
    if (shutdown_ || stopping_ || gen != current_gen_) {
      stale = true;
    } else {
      eos_ = false;
      queued_bytes_ += len;
      ++in_flight_count_;
      ++total_in_flight_;
      const double queued_sec = static_cast<double>(queued_bytes_) / static_cast<double>(kBytesPerSecond);
      if (queued_sec >= low_watermark_sec_) {
        low_watermark_armed_ = true;
      }
      playing_.store(true, std::memory_order_release);
    }
  }
  if (stale) {
    waveOutUnprepareHeader(hwo_, &node->hdr, sizeof(WAVEHDR));
    return Result<void>::success();
  }

  WAVEHDR* hdr_ptr = &node->hdr;
  in_flight_.push_back(std::move(node));

  if (waveOutWrite(hwo_, hdr_ptr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
    auto failed = std::move(in_flight_.back());
    in_flight_.pop_back();
    waveOutUnprepareHeader(hwo_, &failed->hdr, sizeof(WAVEHDR));
    {
      std::scoped_lock lk(state_mu_);
      if (total_in_flight_ > 0) --total_in_flight_;
      if (gen == current_gen_) {
        queued_bytes_ = (queued_bytes_ > len) ? (queued_bytes_ - len) : 0u;
        if (in_flight_count_ > 0) --in_flight_count_;
        if (in_flight_count_ == 0) playing_.store(false, std::memory_order_release);
      }
    }
    cv_.notify_all();
    return Error::make(ErrorDomain::Io, "AUDIO_OUT_WRITE_FAILED", "音频输出写入失败");
  }
  return Result<void>::success();
}

Result<void> PcmAudioPlayer::enqueuePcm(uint64_t gen, std::span<const uint8_t> pcm_bytes) {
  if (pcm_bytes.empty()) return Result<void>::success();
  std::scoped_lock olk(op_mu_);
  {
    std::scoped_lock slk(state_mu_);
    if (shutdown_ || stopping_ || gen != current_gen_) return Result<void>::success();
  }
  if (auto open_res = ensureDeviceOpenLocked(); !open_res) return open_res.error();

  // 处理跨分片遗留的半个采样字节，保证每个 WAVEHDR 严格 16-bit 对齐
  std::vector<uint8_t> combined;
  const uint8_t* ptr = pcm_bytes.data();
  size_t len = pcm_bytes.size();
  if (has_carry_byte_ || (len & 1u) != 0u) {
    combined.reserve(len + (has_carry_byte_ ? 1u : 0u));
    if (has_carry_byte_) {
      combined.push_back(carry_byte_);
      has_carry_byte_ = false;
    }
    combined.insert(combined.end(), ptr, ptr + len);
    if ((combined.size() & 1u) != 0u) {
      carry_byte_ = combined.back();
      combined.pop_back();
      has_carry_byte_ = true;
    }
    ptr = combined.data();
    len = combined.size();
  }

  size_t off = 0;
  while (off < len) {
    const size_t step = std::min(kSliceBytes, len - off);
    if (auto res = submitChunkLocked(gen, ptr + off, step); !res) return res.error();
    off += step;
  }
  return Result<void>::success();
}

void PcmAudioPlayer::markEndOfStream(uint64_t gen) {
  std::function<void()> drained_cb;
  {
    std::scoped_lock olk(op_mu_);
    std::scoped_lock lk(state_mu_);
    if (shutdown_ || stopping_ || gen != current_gen_) return;
    eos_ = true;
    if (in_flight_count_ == 0) {
      playing_.store(false, std::memory_order_release);
      drained_cb = on_drained_;
    }
  }
  cv_.notify_all();
  if (drained_cb) drained_cb();
}

void PcmAudioPlayer::stopImmediate(uint64_t expected_gen) {
  uint64_t stopped_gen = 0;
  {
    std::scoped_lock lk(state_mu_);
    if (expected_gen != 0 && current_gen_ != expected_gen) return;
    stopped_gen = ++current_gen_;
    stopping_ = true;
    eos_ = false;
    low_watermark_armed_ = false;
    queued_bytes_ = 0;
    in_flight_count_ = 0;
    playing_.store(false, std::memory_order_release);
  }
  // 立即唤醒所有阻塞在 waitForQueuedBelow / waitForDrain 的线程
  cv_.notify_all();

  {
    std::scoped_lock olk(op_mu_);
    // 在 op_mu_ 与 state_mu_ 双锁保护下复核代次，避免延迟到达的停播重置新会话音频队列
    {
      std::scoped_lock slk(state_mu_);
      if (current_gen_ != stopped_gen) return;
    }
    has_carry_byte_ = false;
    carry_byte_ = 0;
    if (hwo_) waveOutReset(hwo_);
    if (wave_event_) SetEvent(wave_event_);
  }
}

#else

Result<void> PcmAudioPlayer::enqueuePcm(uint64_t gen, std::span<const uint8_t> /*pcm_bytes*/) {
  {
    std::scoped_lock lk(state_mu_);
    if (shutdown_ || stopping_ || gen != current_gen_) return Result<void>::success();
  }
  return Error::make(ErrorDomain::Io, "UNSUPPORTED_OS", "Native PCM playback requires Windows WinMM");
}

void PcmAudioPlayer::markEndOfStream(uint64_t gen) {
  std::function<void()> drained_cb;
  {
    std::scoped_lock lk(state_mu_);
    if (shutdown_ || stopping_ || gen != current_gen_) return;
    eos_ = true;
    playing_.store(false, std::memory_order_release);
    drained_cb = on_drained_;
  }
  cv_.notify_all();
  if (drained_cb) drained_cb();
}

void PcmAudioPlayer::stopImmediate(uint64_t expected_gen) {
  {
    std::scoped_lock lk(state_mu_);
    if (expected_gen != 0 && current_gen_ != expected_gen) return;
    ++current_gen_;
    queued_bytes_ = 0;
    in_flight_count_ = 0;
    eos_ = false;
    stopping_ = true;
    low_watermark_armed_ = false;
    playing_.store(false, std::memory_order_release);
  }
  cv_.notify_all();
}

#endif

}  // namespace dsh::plugin::audio
