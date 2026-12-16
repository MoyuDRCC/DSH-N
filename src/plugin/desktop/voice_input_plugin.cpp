#include "plugin/desktop/audio/deepseek_audio_client.h"
#include "plugin/desktop/desktop_registrars.h"
#include "plugin/services/voice_input_service.h"

#include "base/crypto.h"
#include "llm/types.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#  include <mmsystem.h>
#endif

namespace dsh::plugin {

namespace {

constexpr uint32_t kSampleRateHz = 16000;
constexpr uint32_t kBytesPerSecond = 32000;   // 16kHz * 1ch * 16bit
constexpr uint32_t kMaxRecordSeconds = 120;   // 最长单次录音 120 秒
constexpr size_t kMaxSamples = static_cast<size_t>(kSampleRateHz) * kMaxRecordSeconds;
constexpr size_t kRingCount = 16;             // 16 个 100ms 循环复用 WAVEHDR 缓冲槽
constexpr size_t kRingChunkSamples = 1600;    // 100ms @ 16kHz = 1600 int16 样本 (3200B)
constexpr size_t kRingChunkBytes = kRingChunkSamples * sizeof(int16_t);

struct VoiceRuntimeConfig {
  std::string provider = "deepseek-asr";  // "deepseek-asr" | "custom-http"
  std::string endpoint = "http://127.0.0.1:8000/v1/audio/transcriptions";
  std::string model = "sensevoice-small";
  std::string cred_ref;
  std::string language = "auto";
  int device_index = -1;
};

std::string trimAsciiWs(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

VoiceRuntimeConfig parseVoiceConfig(const nlohmann::json& cfg) {
  VoiceRuntimeConfig out;
  if (!cfg.is_object()) return out;
  std::string prov = llm::jsonStrOr(cfg, "provider", out.provider);
  out.provider = (prov == "custom-http") ? "custom-http" : "deepseek-asr";
  out.endpoint = trimAsciiWs(llm::jsonStrOr(cfg, "asr_endpoint", out.endpoint));
  out.model = trimAsciiWs(llm::jsonStrOr(cfg, "asr_model", out.model));
  out.cred_ref = trimAsciiWs(llm::jsonStrOr(cfg, "api_key_ref"));
  out.language = llm::jsonStrOr(cfg, "language", "auto");
  if (cfg.contains("device_index")) {
    if (cfg["device_index"].is_number_integer()) {
      out.device_index = cfg["device_index"].get<int>();
    } else if (cfg["device_index"].is_string()) {
      try {
        out.device_index = std::stoi(cfg["device_index"].get<std::string>());
      } catch (...) {
      }
    }
  }
  return out;
}

struct CachedAudioAuth {
  bool ready = false;
  bool has_account = false;
  bool has_api_key = false;
  bool operator==(const CachedAudioAuth&) const = default;
};

constexpr auto kAuthCacheTtl = std::chrono::seconds(5);

// 语音输入服务实现（WinMM 16kHz 单声道 120s 采集 + 试麦实时电平 + DeepSeek 云端/自定义 HTTP 双引擎转写）
class VoiceInputServiceImpl final : public VoiceInputService,
                                    public std::enable_shared_from_this<VoiceInputServiceImpl> {
public:
  VoiceInputServiceImpl(audio::DeepSeekAudioDeps deps,
                        ThreadPool* pool,
                        VoiceRuntimeConfig cfg)
      : deps_(std::move(deps)),
        pool_(pool),
        cfg_(std::move(cfg)) {}

  ~VoiceInputServiceImpl() override {
    shutdownAndDrain();
  }

  void shutdownAndDrain() {
    // 先置停机标记并取消在途请求，阻止新的录音/试麦启动后再关闭硬件并等待任务排空
    {
      std::scoped_lock tlk(task_mu_);
      stopping_service_ = true;
      stopping_flag_.store(true, std::memory_order_release);
      stop_src_.request_stop();
    }
    {
      std::scoped_lock nlk(notify_mu_);
      ui_notify_ = nullptr;
    }
    {
      std::scoped_lock lk(mu_);
#if defined(_WIN32)
      stopWaveInLocked();
#endif
    }
    std::unique_lock tlk(task_mu_);
    task_cv_.wait(tlk, [&]() { return active_tasks_ == 0 && auth_tasks_ == 0; });
  }

  void updateConfig(VoiceRuntimeConfig next_cfg) {
    bool restart_preview = false;
    {
      std::scoped_lock lk(mu_);
      const bool dev_changed = (cfg_.device_index != next_cfg.device_index);
      cfg_ = std::move(next_cfg);
      if (dev_changed && previewing_.load(std::memory_order_acquire) &&
          !recording_.load(std::memory_order_acquire)) {
#if defined(_WIN32)
        stopWaveInLocked();
#endif
        restart_preview = true;
      }
    }
    invalidateAuthCache();
    if (restart_preview) {
      (void)startLevelPreview();
      return;
    }
    notifyUi();
  }

  // 标记音频凭据缓存失效并在后台线程池触发异步刷新
  void invalidateAuthCache() {
    {
      std::scoped_lock alk(auth_mu_);
      auth_dirty_ = true;
    }
    refreshAuthAsync(false);
  }

  // 后台异步探测音频凭据并刷新内存缓存，避免在 UI 线程同步读盘
  void refreshAuthAsync(bool force = false) const {
    const auto now = std::chrono::steady_clock::now();
    {
      std::scoped_lock alk(auth_mu_);
      if (auth_refreshing_) return;
      const bool expired = !auth_initialized_ || (now - last_auth_probe_ >= kAuthCacheTtl);
      if (!force && !auth_dirty_ && !expired) return;
      auth_refreshing_ = true;
      auth_dirty_ = false;
    }
    if (!pool_) {
      const auto auth = audio::probeDeepSeekAudioAuth(deps_);
      const bool changed = commitAuthProbe(auth);
      {
        std::scoped_lock alk(auth_mu_);
        auth_refreshing_ = false;
      }
      if (changed && !stopping_flag_.load(std::memory_order_acquire)) notifyUi();
      return;
    }
    bool can_run = false;
    {
      std::scoped_lock tlk(task_mu_);
      if (!stopping_service_) {
        ++auth_tasks_;
        can_run = true;
      }
    }
    if (!can_run) {
      std::scoped_lock alk(auth_mu_);
      auth_refreshing_ = false;
      return;
    }
    auto self = shared_from_this();
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      {
        std::scoped_lock alk(self->auth_mu_);
        self->auth_refreshing_ = false;
      }
      {
        std::scoped_lock tlk(self->task_mu_);
        if (self->auth_tasks_ > 0) --self->auth_tasks_;
      }
      self->task_cv_.notify_all();
    });
    pool_->post([guard = std::move(guard), self]() {
      if (self->stopping_flag_.load(std::memory_order_acquire)) return;
      const auto auth = audio::probeDeepSeekAudioAuth(self->deps_);
      const bool changed = self->commitAuthProbe(auth);
      if (changed && !self->stopping_flag_.load(std::memory_order_acquire)) self->notifyUi();
    });
  }

  bool isRecording() const noexcept override { return recording_.load(std::memory_order_acquire); }
  bool isTranscribing() const noexcept override { return transcribing_.load(std::memory_order_acquire); }
  bool isPreviewingLevel() const noexcept override { return previewing_.load(std::memory_order_acquire); }
  bool reachedDurationCap() const noexcept override { return capped_.load(std::memory_order_acquire); }
  float currentInputLevel() const noexcept override { return input_level_.load(std::memory_order_relaxed); }

  std::string lastError() const override {
    std::scoped_lock lk(mu_);
    return last_err_;
  }

  std::string lastErrorCode() const override {
    std::scoped_lock lk(mu_);
    return last_err_code_;
  }

  VoiceEngineStatus engineStatus() const override {
    VoiceRuntimeConfig cfg_snap;
    {
      std::scoped_lock lk(mu_);
      cfg_snap = cfg_;
    }
    CachedAudioAuth auth_snap;
    bool need_async_refresh = false;
    {
      std::scoped_lock alk(auth_mu_);
      auth_snap = cached_auth_;
      if (pool_ && !auth_refreshing_) {
        const auto now = std::chrono::steady_clock::now();
        need_async_refresh = auth_dirty_ || !auth_initialized_ || (now - last_auth_probe_ >= kAuthCacheTtl);
      }
    }
    if (need_async_refresh) refreshAuthAsync(false);
    VoiceEngineStatus st;
    st.configured_provider = cfg_snap.provider;
    st.has_account = auth_snap.has_account;
    st.has_api_key = auth_snap.has_api_key;
    if (cfg_snap.provider == "custom-http") {
      st.ready = !cfg_snap.endpoint.empty();
      if (!st.ready) st.error_code = "no-asr-endpoint";
    } else {
      st.ready = auth_snap.ready;
      if (!st.ready) st.error_code = "sign-in-required";
    }
    return st;
  }

  void setUiNotify(std::function<void()> cb) override {
    std::scoped_lock nlk(notify_mu_);
    ui_notify_ = std::move(cb);
  }

  std::vector<std::pair<int, std::wstring>> listInputDevices() const override {
    std::vector<std::pair<int, std::wstring>> list;
    list.emplace_back(-1, L"系统默认麦克风 (System Default)");
#if defined(_WIN32)
    const UINT count = waveInGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
      WAVEINCAPSW caps{};
      if (waveInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
        list.emplace_back(static_cast<int>(i), std::wstring(caps.szPname));
      }
    }
#endif
    return list;
  }

  // 试麦实时电平预览：仅打开 WinMM 计算 RMS 电平供绘制期读取原子值刷新，不落盘不转写
  Result<void> startLevelPreview() override {
#if defined(_WIN32)
    {
      std::scoped_lock tlk(task_mu_);
      if (stopping_service_) {
        return Error::make(ErrorDomain::Cancelled, "cancelled", "Voice plugin is shutting down");
      }
    }
    {
      std::scoped_lock lk(mu_);
      if (stopping_flag_.load(std::memory_order_acquire)) {
        return Error::make(ErrorDomain::Cancelled, "cancelled", "Voice plugin is shutting down");
      }
      if (recording_.load(std::memory_order_acquire)) {
        return Error::make(ErrorDomain::Io, "RECORDING_ACTIVE", "正在录音，无法同时启动试麦");
      }
      if (previewing_.load(std::memory_order_acquire)) return Result<void>::success();
      stopWaveInLocked();

      auto res = openWaveInLocked(/*for_recording=*/false);
      if (!res) return res.error();
    }
    notifyUi();
    return Result<void>::success();
#else
    return Error::make(ErrorDomain::Io, "UNSUPPORTED_OS", "Native WinMM voice capture requires Windows");
#endif
  }

  void stopLevelPreview() override {
#if defined(_WIN32)
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      if (previewing_.load(std::memory_order_acquire) &&
          !recording_.load(std::memory_order_acquire)) {
        stopWaveInLocked();
        changed = true;
      }
    }
    if (changed) notifyUi();
#endif
  }

  Result<void> startRecording() override {
#if defined(_WIN32)
    {
      std::scoped_lock tlk(task_mu_);
      if (stopping_service_) {
        return Error::make(ErrorDomain::Cancelled, "cancelled", "Voice plugin is shutting down");
      }
      if (active_tasks_ > 0) {
        return Error::make(ErrorDomain::Io, "TRANSCRIBING_ACTIVE", "正在语音转写中，请稍后再试");
      }
    }
    {
      std::scoped_lock lk(mu_);
      if (stopping_flag_.load(std::memory_order_acquire)) {
        return Error::make(ErrorDomain::Cancelled, "cancelled", "Voice plugin is shutting down");
      }
      if (recording_.load(std::memory_order_acquire)) return Result<void>::success();
      if (transcribing_.load(std::memory_order_acquire)) {
        return Error::make(ErrorDomain::Io, "TRANSCRIBING_ACTIVE", "正在语音转写中，请稍后再试");
      }
      // 开始正式录音前自动关闭试麦预览，释放当前麦克风句柄
      stopWaveInLocked();
      {
        std::scoped_lock plk(pcm_mu_);
        pcm_samples_.clear();
        pcm_samples_.reserve(kMaxSamples);
      }

      auto res = openWaveInLocked(/*for_recording=*/true);
      if (!res) {
        std::scoped_lock plk(pcm_mu_);
        std::vector<int16_t>().swap(pcm_samples_);
        return res.error();
      }
      last_err_.clear();
      last_err_code_.clear();
    }
    notifyUi();
    return Result<void>::success();
#else
    return Error::make(ErrorDomain::Io, "UNSUPPORTED_OS", "Native WinMM voice capture requires Windows");
#endif
  }

  void cancelRecording() override {
#if defined(_WIN32)
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      if (recording_.load(std::memory_order_acquire) ||
          capped_.load(std::memory_order_acquire) ||
          hwave_) {
        stopWaveInLocked();
        last_err_.clear();
        last_err_code_.clear();
        changed = true;
      }
    }
    if (changed) {
      {
        std::scoped_lock plk(pcm_mu_);
        std::vector<int16_t>().swap(pcm_samples_);
      }
      notifyUi();
    }
#endif
  }

  // 结束录音并异步转写：严禁在持有 mu_ 期间调用外部回调，避免回调重入查询状态导致自死锁
  void stopAndTranscribeAsync(std::function<void(Result<std::string>)> on_done) override {
#if defined(_WIN32)
    std::vector<uint8_t> wav_bytes;
    VoiceRuntimeConfig cfg_snap;
    std::optional<Error> immediate_err;
    bool should_notify = false;
    {
      std::scoped_lock lk(mu_);
      if (!recording_.load(std::memory_order_acquire) &&
          !capped_.load(std::memory_order_acquire)) {
        immediate_err = Error::make(ErrorDomain::Io, "NOT_RECORDING", "当前未处于录音状态");
      } else {
        stopWaveInLocked(/*drain_tail=*/true);
        std::vector<int16_t> recorded_samples;
        {
          std::scoped_lock plk(pcm_mu_);
          recorded_samples.swap(pcm_samples_);
        }
        cfg_snap = cfg_;
        should_notify = true;
        if (recorded_samples.size() < 800) {
          last_err_code_ = "audio-too-short";
          last_err_ = "录音时长过短";
          immediate_err = Error::make(ErrorDomain::Io, last_err_code_, last_err_);
        } else {
          wav_bytes = buildWavFile(reinterpret_cast<const uint8_t*>(recorded_samples.data()),
                                   static_cast<uint32_t>(recorded_samples.size() * sizeof(int16_t)));
        }
      }
    }

    if (!immediate_err) {
      std::scoped_lock tlk(task_mu_);
      if (stopping_service_) {
        immediate_err = Error::make(ErrorDomain::Cancelled, "cancelled", "Voice plugin is shutting down");
      } else {
        ++active_tasks_;
        transcribing_.store(true, std::memory_order_release);
      }
    }
    if (should_notify) notifyUi();
    if (immediate_err) {
      if (on_done) on_done(std::move(*immediate_err));
      return;
    }

    auto self = shared_from_this();
    // 由闭包持有 RAII 计数守卫：确保回调与通知全部完成（或线程池停机丢弃任务）后才递减 active_tasks_
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      {
        std::scoped_lock tlk(self->task_mu_);
        if (self->active_tasks_ > 0) --self->active_tasks_;
        self->transcribing_.store(self->active_tasks_ > 0, std::memory_order_release);
      }
      self->task_cv_.notify_all();
    });

    auto job = [guard = std::move(guard), self, cfg_snap = std::move(cfg_snap),
                wav = std::move(wav_bytes), cb = std::move(on_done)]() mutable {
      Result<std::string> res = self->sendTranscriptionRequest(wav, cfg_snap, self->stop_src_.get_token());
      {
        std::scoped_lock lk(self->mu_);
        if (!res) {
          self->last_err_code_ = res.error().code;
          self->last_err_ = res.error().message;
        } else {
          self->last_err_code_.clear();
          self->last_err_.clear();
        }
      }
      self->transcribing_.store(false, std::memory_order_release);
      if (!self->stop_src_.stop_requested()) {
        if (cb) cb(std::move(res));
        self->notifyUi();
      }
    };

    if (pool_) pool_->post(std::move(job));
    else job();
#else
    if (on_done) on_done(Error::make(ErrorDomain::Io, "UNSUPPORTED_OS", "Unsupported platform"));
#endif
  }

private:
  bool commitAuthProbe(const audio::DeepSeekAudioAuth& auth) const {
    const CachedAudioAuth next{auth.ready(), auth.has_account, auth.has_api_key};
    std::scoped_lock alk(auth_mu_);
    const bool changed = (cached_auth_ != next);
    cached_auth_ = next;
    auth_initialized_ = true;
    last_auth_probe_ = std::chrono::steady_clock::now();
    return changed;
  }

  void notifyUi() const {
    std::function<void()> cb;
    {
      std::scoped_lock nlk(notify_mu_);
      cb = ui_notify_;
    }
    if (cb) cb();
  }

#if defined(_WIN32)
  // 打开 WinMM 采集通道（CALLBACK_EVENT + 专用采集线程；for_recording=true 正式录音，false 试麦预览）
  Result<void> openWaveInLocked(bool for_recording) {
    WAVEFORMATEX fmt{};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 1;
    fmt.nSamplesPerSec = kSampleRateHz;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 2;
    fmt.nAvgBytesPerSec = kBytesPerSecond;

    const UINT num_devs = waveInGetNumDevs();
    UINT dev_id = WAVE_MAPPER;
    if (cfg_.device_index >= 0 && static_cast<UINT>(cfg_.device_index) < num_devs) {
      dev_id = static_cast<UINT>(cfg_.device_index);
    }

    wave_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wave_event_) {
      last_err_code_ = "mic-open-failed";
      last_err_ = "无法创建音频采集通知事件";
      return Error::make(ErrorDomain::Io, last_err_code_, last_err_);
    }

    closing_.store(false, std::memory_order_release);
    capped_.store(false, std::memory_order_release);
    input_level_.store(0.f, std::memory_order_relaxed);

    MMRESULT mr = waveInOpen(&hwave_, dev_id, &fmt,
                             reinterpret_cast<DWORD_PTR>(wave_event_),
                             0,
                             CALLBACK_EVENT);
    if ((mr != MMSYSERR_NOERROR || !hwave_) && dev_id != WAVE_MAPPER) {
      // 配置的外部麦克风不可用时回退至系统默认输入设备
      mr = waveInOpen(&hwave_, WAVE_MAPPER, &fmt,
                      reinterpret_cast<DWORD_PTR>(wave_event_),
                      0,
                      CALLBACK_EVENT);
    }
    if (mr != MMSYSERR_NOERROR || !hwave_) {
      CloseHandle(wave_event_);
      wave_event_ = nullptr;
      last_err_code_ = "mic-open-failed";
      last_err_ = "未检测到可用麦克风输入设备";
      return Error::make(ErrorDomain::Io, last_err_code_, last_err_);
    }

    next_ring_idx_ = 0;
    ring_buf_.assign(kRingCount * kRingChunkSamples, 0);
    wave_hdrs_.assign(kRingCount, WAVEHDR{});
    for (size_t i = 0; i < kRingCount; ++i) {
      auto& hdr = wave_hdrs_[i];
      hdr.lpData = reinterpret_cast<LPSTR>(ring_buf_.data() + i * kRingChunkSamples);
      hdr.dwBufferLength = static_cast<DWORD>(kRingChunkBytes);
      if (waveInPrepareHeader(hwave_, &hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
        waveInAddBuffer(hwave_, &hdr, sizeof(WAVEHDR));
      }
    }

    recording_.store(for_recording, std::memory_order_release);
    previewing_.store(!for_recording, std::memory_order_release);
    waveInStart(hwave_);
    capture_thread_ = std::thread([this]() { captureLoop(); });
    return Result<void>::success();
  }

  // 专用采集线程：响应 WinMM CALLBACK_EVENT，按环形 FIFO 顺序消费 WHDR_DONE 缓冲并重新入队
  void captureLoop() {
    while (true) {
      const DWORD rc = WaitForSingleObject(wave_event_, INFINITE);
      if (rc != WAIT_OBJECT_0) break;
      if (closing_.load(std::memory_order_acquire)) break;

      const bool is_recording = recording_.load(std::memory_order_acquire);
      const bool is_previewing = previewing_.load(std::memory_order_acquire);
      bool just_capped = false;

      size_t scanned = 0;
      while (scanned < wave_hdrs_.size()) {
        // 先检查停采标志再推进环形游标，避免 drain_tail=true 时漏掉末尾 100ms 缓冲
        if (closing_.load(std::memory_order_acquire)) break;
        auto& hdr = wave_hdrs_[next_ring_idx_];
        if ((hdr.dwFlags & WHDR_DONE) == 0) break;

        ++scanned;
        next_ring_idx_ = (next_ring_idx_ + 1) % wave_hdrs_.size();

        const size_t sample_count = hdr.dwBytesRecorded / sizeof(int16_t);
        bool room_left = true;

        if (sample_count > 0 && hdr.lpData) {
          const auto* samples = reinterpret_cast<const int16_t*>(hdr.lpData);
          if (!closing_.load(std::memory_order_acquire)) {
            double sum_sq = 0.0;
            for (size_t i = 0; i < sample_count; ++i) {
              const double norm = static_cast<double>(samples[i]) / 32768.0;
              sum_sq += norm * norm;
            }
            const double rms = std::sqrt(sum_sq / static_cast<double>(sample_count));
            input_level_.store(std::clamp(static_cast<float>(rms * 3.5), 0.f, 1.f),
                               std::memory_order_relaxed);
          }
          if (is_recording) {
            {
              std::scoped_lock plk(pcm_mu_);
              const size_t cur = pcm_samples_.size();
              const size_t space = cur < kMaxSamples ? (kMaxSamples - cur) : 0;
              const size_t take = std::min(sample_count, space);
              if (take > 0) {
                pcm_samples_.insert(pcm_samples_.end(), samples, samples + take);
              }
              room_left = pcm_samples_.size() < kMaxSamples;
            }
            if (!room_left && !capped_.exchange(true, std::memory_order_acq_rel)) {
              just_capped = true;
              closing_.store(true, std::memory_order_release);
              input_level_.store(0.f, std::memory_order_relaxed);
            }
          }
        } else if (!closing_.load(std::memory_order_acquire)) {
          input_level_.store(0.f, std::memory_order_relaxed);
        }

        // 消费完成后立即清零该缓冲计数与 DONE 标志，防止停采尾排时重复抽取同一块样本
        hdr.dwBytesRecorded = 0;
        hdr.dwFlags &= ~static_cast<DWORD>(WHDR_DONE);

        const bool keep_running =
            !closing_.load(std::memory_order_acquire) &&
            ((is_recording && room_left && !capped_.load(std::memory_order_acquire)) || is_previewing);
        if (keep_running) {
          waveInAddBuffer(hwave_, &hdr, sizeof(WAVEHDR));
        }
        if (just_capped || closing_.load(std::memory_order_acquire)) break;
      }

      if (just_capped) {
        // 到达 120s 上限后异步关闭采集硬件并通知 UI 自动提交转写（保留 recording_ 与 pcm_samples_）
        if (pool_) {
          std::weak_ptr<VoiceInputServiceImpl> wself = weak_from_this();
          pool_->post([wself]() {
            if (auto s = wself.lock()) {
              {
                std::scoped_lock lk(s->mu_);
                if (s->capped_.load(std::memory_order_acquire) && s->hwave_) {
                  s->closeWaveInHandleLocked();
                }
              }
              s->notifyUi();
            }
          });
        } else {
          notifyUi();
        }
        break;
      }
    }
  }

  // 安全关闭 WinMM 采集设备：先置停止标志并 join 采集线程，再重置/卸载缓冲并释放句柄与 ring_buf_
  void closeWaveInHandleLocked(bool drain_tail = false) {
    closing_.store(true, std::memory_order_release);
    if (wave_event_) SetEvent(wave_event_);
    if (capture_thread_.joinable()) {
      capture_thread_.join();
    }
    if (hwave_) {
      waveInStop(hwave_);
      waveInReset(hwave_);
      if (drain_tail && !capped_.load(std::memory_order_acquire) && !wave_hdrs_.empty()) {
        std::scoped_lock plk(pcm_mu_);
        for (size_t step = 0; step < wave_hdrs_.size(); ++step) {
          const auto& hdr = wave_hdrs_[(next_ring_idx_ + step) % wave_hdrs_.size()];
          const size_t sample_count = hdr.dwBytesRecorded / sizeof(int16_t);
          if (sample_count == 0 || !hdr.lpData) break;
          const size_t cur = pcm_samples_.size();
          const size_t space = cur < kMaxSamples ? (kMaxSamples - cur) : 0;
          const size_t take = std::min(sample_count, space);
          if (take > 0) {
            const auto* samples = reinterpret_cast<const int16_t*>(hdr.lpData);
            pcm_samples_.insert(pcm_samples_.end(), samples, samples + take);
          }
          if (pcm_samples_.size() >= kMaxSamples) break;
        }
      }
      for (auto& h : wave_hdrs_) {
        if (h.dwFlags & WHDR_PREPARED) {
          waveInUnprepareHeader(hwave_, &h, sizeof(WAVEHDR));
        }
      }
      waveInClose(hwave_);
      hwave_ = nullptr;
    }
    if (wave_event_) {
      CloseHandle(wave_event_);
      wave_event_ = nullptr;
    }
    next_ring_idx_ = 0;
    wave_hdrs_.clear();
    ring_buf_.clear();
    input_level_.store(0.f, std::memory_order_relaxed);
  }

  // 停止 WinMM 采集并复位全部采集状态
  void stopWaveInLocked(bool drain_tail = false) {
    closing_.store(true, std::memory_order_release);
    recording_.store(false, std::memory_order_release);
    previewing_.store(false, std::memory_order_release);
    closeWaveInHandleLocked(drain_tail);
    capped_.store(false, std::memory_order_release);
  }

  static std::vector<uint8_t> buildWavFile(const uint8_t* pcm, uint32_t pcm_len) {
    std::vector<uint8_t> out(44 + pcm_len);
    auto writeU32 = [&](size_t off, uint32_t v) { std::memcpy(out.data() + off, &v, 4); };
    auto writeU16 = [&](size_t off, uint16_t v) { std::memcpy(out.data() + off, &v, 2); };
    std::memcpy(out.data(), "RIFF", 4);
    writeU32(4, 36 + pcm_len);
    std::memcpy(out.data() + 8, "WAVEfmt ", 8);
    writeU32(16, 16);
    writeU16(20, 1);
    writeU16(22, 1);
    writeU32(24, kSampleRateHz);
    writeU32(28, kBytesPerSecond);
    writeU16(32, 2);
    writeU16(34, 16);
    std::memcpy(out.data() + 36, "data", 4);
    writeU32(40, pcm_len);
    std::memcpy(out.data() + 44, pcm, pcm_len);
    return out;
  }
#endif

  Result<std::string> sendTranscriptionRequest(const std::vector<uint8_t>& wav,
                                               const VoiceRuntimeConfig& cfg,
                                               std::stop_token stop) {
    if (cfg.provider != "custom-http") {
      const auto auth = audio::probeDeepSeekAudioAuth(deps_);
      (void)commitAuthProbe(auth);
      return audio::transcribeViaDeepSeekAsr(deps_, auth, wav, cfg.language, stop);
    }

    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "cancelled", "语音识别已取消");
    }
    if (cfg.endpoint.empty() || !deps_.http) {
      return Error::make(ErrorDomain::Internal, "no-asr-endpoint",
                         "请先在语音输入插件设置中配置自定义 ASR 转写端点 URL");
    }
    const std::string boundary = "----DSHVoiceBoundary" + crypto::randomUuidV4().substr(0, 8);
    std::string body;
    body.reserve(wav.size() + 640);
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n" + cfg.model + "\r\n";
    if (!cfg.language.empty() && cfg.language != "auto") {
      body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n" + cfg.language + "\r\n";
    }
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n";
    body += "Content-Type: audio/wav\r\n\r\n";
    body.append(reinterpret_cast<const char*>(wav.data()), wav.size());
    body += "\r\n--" + boundary + "--\r\n";

    net::HttpRequest req;
    req.method = "POST";
    req.url = cfg.endpoint;
    req.body = std::move(body);
    req.idle_timeout_ms = 45000;
    req.headers.emplace_back("Content-Type", "multipart/form-data; boundary=" + boundary);
    if (!cfg.cred_ref.empty() && deps_.creds) {
      if (auto tok = deps_.creds->resolve(cfg.cred_ref);
          tok && tok.value().has_value() && !tok.value()->secret.empty()) {
        const std::string_view sec = tok.value()->secret.expose();
        // 拒绝含 CR/LF/NUL 或控制字符的凭据，防止畸形或注入 HTTP 鉴权头
        for (unsigned char c : sec) {
          if (c < 0x20u || c == 0x7Fu) {
            return Error::make(ErrorDomain::Credential, "api-key-invalid",
                               "自定义 ASR 凭据包含非法换行或控制字符");
          }
        }
        req.headers.emplace_back("Authorization", "Bearer " + std::string(sec));
      }
    }

    auto res = deps_.http->sendBuffered(req, stop, 256u * 1024u);
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "cancelled", "语音识别已取消");
    }
    if (!res) {
      return Error::make(ErrorDomain::Network, "network-error",
                         "自定义 ASR 请求失败: " + res.error().message, true);
    }
    const int status = res.value().first.status_code;
    if (status == 401) {
      return Error::make(ErrorDomain::Credential, "api-key-invalid", "自定义 ASR 端点鉴权失败（HTTP 401）");
    }
    if (status >= 400) {
      return Error::make(ErrorDomain::Network, "service-unavailable",
                         "ASR HTTP " + std::to_string(status) + ": " + res.value().second);
    }
    std::string text;
    try {
      auto j = nlohmann::json::parse(res.value().second);
      if (j.is_object() && j.contains("text") && j["text"].is_string()) {
        text = j["text"].get<std::string>();
      } else {
        text = res.value().second;
      }
    } catch (...) {
      text = res.value().second;
    }
    text = trimAsciiWs(text);
    if (text.empty()) {
      return Error::make(ErrorDomain::Format, "empty-transcript", "未识别到有效语音内容");
    }
    return text;
  }

  audio::DeepSeekAudioDeps deps_;
  ThreadPool* pool_ = nullptr;
  VoiceRuntimeConfig cfg_;

  mutable std::mutex task_mu_;
  mutable std::condition_variable task_cv_;
  std::stop_source stop_src_;
  bool stopping_service_ = false;
  std::atomic<bool> stopping_flag_{false};
  size_t active_tasks_ = 0;
  mutable size_t auth_tasks_ = 0;
  mutable std::mutex auth_mu_;
  mutable CachedAudioAuth cached_auth_;
  mutable bool auth_initialized_ = false;
  mutable bool auth_dirty_ = true;
  mutable bool auth_refreshing_ = false;
  mutable std::chrono::steady_clock::time_point last_auth_probe_{};

  mutable std::mutex mu_;
  mutable std::mutex pcm_mu_;
  mutable std::mutex notify_mu_;
  std::atomic<bool> recording_{false};
  std::atomic<bool> previewing_{false};
  std::atomic<bool> transcribing_{false};
  std::atomic<bool> closing_{false};
  std::atomic<bool> capped_{false};
  std::atomic<float> input_level_{0.f};
  std::string last_err_;
  std::string last_err_code_;
  std::function<void()> ui_notify_;
#if defined(_WIN32)
  HWAVEIN hwave_ = nullptr;
  HANDLE wave_event_ = nullptr;
  std::thread capture_thread_;
  size_t next_ring_idx_ = 0;
  std::vector<WAVEHDR> wave_hdrs_;
  std::vector<int16_t> ring_buf_;
  std::vector<int16_t> pcm_samples_;
#endif
};

class VoiceInputPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (svc_) {
      svc_->updateConfig(parseVoiceConfig(new_config));
    }
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    audio::DeepSeekAudioDeps deps{
        ctx.httpPtr(), ctx.credentialStorePtr(), ctx.providersPtr()};
    svc_ = std::make_shared<VoiceInputServiceImpl>(
        std::move(deps), ctx.threadPool(), parseVoiceConfig(ctx.config()));
    svc_->refreshAuthAsync(true);
    auto svc_ref = svc_;
    ctx.defer([svc_ref]() { svc_ref->shutdownAndDrain(); });
    ctx.provideService<VoiceInputService>(svc_);
    return Result<void>::success();
  }

private:
  std::shared_ptr<VoiceInputServiceImpl> svc_;
};

constexpr const char* kVoiceDetailZh = R"MD(## 功能说明

在对话输入框右侧提供原生麦克风语音输入按钮，支持 **DeepSeek 云端语音识别**（已登录 DeepSeek 账号或配置 `DEEPSEEK_API_KEY` 即可开箱即用）以及自定义本地 OpenAI 兼容 ASR 端点（如 `whisper.cpp`、`sherpa-onnx`、`SenseVoice` HTTP 服务）：

- **长达 120 秒连续录音与试麦电平**：采用 Windows 原生 16kHz 单声道 PCM 采集，支持输入设备选择、设置页实时试麦电平预览、中途取消及到达 120 秒自动提交转写。
- **双引擎灵活切换**：默认使用 DeepSeek 云端识别，无需手动部署服务；也可切换为自定义 `/v1/audio/transcriptions` 端点并配置模型名与凭据引用。
)MD";

constexpr const char* kVoiceDetailEn = R"MD(## Overview

Adds a native microphone dictation button to the composer, supporting **DeepSeek Cloud ASR** (ready out of the box with a DeepSeek account sign-in or `DEEPSEEK_API_KEY`) as well as custom local OpenAI-compatible `/v1/audio/transcriptions` endpoints (such as `whisper.cpp`, `sherpa-onnx`, or SenseVoice HTTP servers):

- **Up to 120s recording & live mic test**: Captures 16kHz mono PCM via native Windows WinMM with device selection, real-time RMS level preview, cancellation, and automatic submission when reaching the 120s cap.
- **Dual recognition providers**: Defaults to DeepSeek cloud speech recognition with zero server setup, with an optional switch to a custom OpenAI-compatible ASR endpoint.
)MD";

}  // namespace

void registerVoiceInputPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "voice-input";
  m.package_name = "@deepseek-ai/dsh-experimental-voice-input-bundle";
  m.name_zh = "语音输入";
  m.name_en = "Voice input";
  m.desc_zh = "支持 DeepSeek 云端语音识别（账号或 API Key 开箱即用）以及自定义本地 OpenAI 兼容 ASR 端点。";
  m.desc_en = "Dictate with DeepSeek cloud speech recognition (ready with an account or API key) or a custom OpenAI-compatible ASR endpoint.";
  m.detail_zh = kVoiceDetailZh;
  m.detail_en = kVoiceDetailEn;
  m.icon = "mic";
  m.experimental = true;
  m.listed_by_default = true;
  m.default_enabled = false;

  ConfigFieldSpec provider_spec;
  provider_spec.key = "provider";
  provider_spec.title_zh = "识别引擎";
  provider_spec.title_en = "Recognition Provider";
  provider_spec.desc_zh = "默认使用 DeepSeek 云端识别（无需配置地址），也可切换至自定义 OpenAI 兼容端点";
  provider_spec.desc_en = "Uses DeepSeek cloud ASR by default, or switches to a custom OpenAI-compatible ASR endpoint";
  provider_spec.kind = ConfigFieldKind::Select;
  provider_spec.default_value = "deepseek-asr";
  provider_spec.options = {
      {"deepseek-asr", "DeepSeek 云端识别（账号 / API Key）"},
      {"custom-http", "自定义 OpenAI 兼容端点（本机 / 远端）"},
  };
  provider_spec.options_en = {
      {"deepseek-asr", "DeepSeek Cloud ASR (Account / API Key)"},
      {"custom-http", "Custom OpenAI-Compatible Endpoint"},
  };

  ConfigFieldSpec lang_spec;
  lang_spec.key = "language";
  lang_spec.title_zh = "识别语言";
  lang_spec.title_en = "Recognition Language";
  lang_spec.desc_zh = "选择自动语种检测或指定目标说话语种（供自定义端点提示使用）";
  lang_spec.desc_en = "Automatic detection or explicit spoken language hint (for custom endpoints)";
  lang_spec.kind = ConfigFieldKind::Select;
  lang_spec.default_value = "auto";
  lang_spec.options = {
      {"auto", "自动检测 (Auto)"},
      {"zh", "中文（普通话）"},
      {"en", "英语 (English)"},
      {"yue", "粤语 (Cantonese)"},
      {"ja", "日语 (Japanese)"},
      {"es", "西班牙语 (Spanish)"},
      {"fr", "法语 (French)"},
      {"de", "德语 (German)"},
      {"ru", "俄语 (Russian)"},
      {"pt", "葡萄牙语 (Portuguese)"},
      {"ko", "韩语 (Korean)"},
  };
  lang_spec.options_en = {
      {"auto", "Auto detect"},
      {"zh", "Chinese (Mandarin)"},
      {"en", "English"},
      {"yue", "Cantonese"},
      {"ja", "Japanese"},
      {"es", "Spanish"},
      {"fr", "French"},
      {"de", "German"},
      {"ru", "Russian"},
      {"pt", "Portuguese"},
      {"ko", "Korean"},
  };

  ConfigFieldSpec dev_spec;
  dev_spec.key = "device_index";
  dev_spec.title_zh = "麦克风设备序号";
  dev_spec.title_en = "Input Device Index";
  dev_spec.desc_zh = "-1 表示系统默认麦克风（WAVE_MAPPER），0 及以上对应指定录音设备";
  dev_spec.desc_en = "-1 uses the system default microphone (WAVE_MAPPER); 0+ selects a specific input device";
  dev_spec.kind = ConfigFieldKind::Int;
  dev_spec.default_value = -1;
  dev_spec.min_int = -1;
  dev_spec.max_int = 64;

  m.config_schema = {
      std::move(provider_spec),
      std::move(lang_spec),
      std::move(dev_spec),
      {"asr_endpoint", "自定义 ASR API 地址", "Custom ASR Endpoint URL",
       "仅在切换为自定义端点时生效，兼容 OpenAI /v1/audio/transcriptions（如本机 whisper.cpp / sherpa-onnx）",
       "Used only with custom-http provider; OpenAI-compatible /v1/audio/transcriptions URL",
       ConfigFieldKind::String, "http://127.0.0.1:8000/v1/audio/transcriptions", 0, 0, {}},
      {"asr_model", "自定义转写模型名称", "Custom ASR Model Name",
       "例如 whisper-1 或 sensevoice-small（仅自定义端点使用）",
       "ASR model identifier for custom-http provider",
       ConfigFieldKind::String, "sensevoice-small", 0, 0, {}},
      {"api_key_ref", "自定义端点凭据引用名", "Custom Endpoint Credential Ref",
       "自定义端点需要鉴权时填入凭据管理器中的密钥引用名",
       "Optional credential store reference for custom-http provider",
       ConfigFieldKind::SecretRef, "", 0, 0, {}},
  };
  m.declared_components = {
      {"service", "speech-to-text-deepseek", "DeepSeek cloud ASR & WinMM 16kHz audio capture service", true, false, "DeepSeek 云端语音识别与 WinMM 16kHz 音频采集服务"},
      {"service", "ui-voice-input", "Composer microphone recording & dictation control", true, false, "输入框麦克风录音与语音听写控件"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<VoiceInputPlugin>(); });
}

}  // namespace dsh::plugin
