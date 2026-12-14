#include "plugin/desktop/desktop_registrars.h"
#include "plugin/services/voice_input_service.h"

#include "base/crypto.h"
#include "llm/types.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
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
  std::string endpoint = "http://127.0.0.1:8000/v1/audio/transcriptions";
  std::string model = "sensevoice-small";
  std::string cred_ref;
  std::string language = "auto";
  int device_index = -1;
};

VoiceRuntimeConfig parseVoiceConfig(const nlohmann::json& cfg) {
  VoiceRuntimeConfig out;
  if (!cfg.is_object()) return out;
  out.endpoint = llm::jsonStrOr(cfg, "asr_endpoint", out.endpoint);
  out.model = llm::jsonStrOr(cfg, "asr_model", out.model);
  out.cred_ref = llm::jsonStrOr(cfg, "api_key_ref");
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

// 语音输入服务实现（WinMM 16kHz 单声道 120s 分片采集 + 实时 RMS 电平 + SenseVoice/OpenAI 兼容转写）
class VoiceInputServiceImpl final : public VoiceInputService,
                                    public std::enable_shared_from_this<VoiceInputServiceImpl> {
public:
  VoiceInputServiceImpl(std::shared_ptr<net::IHttpTransport> http,
                        std::shared_ptr<compat::CredentialStore> creds,
                        ThreadPool* pool,
                        VoiceRuntimeConfig cfg)
      : http_(std::move(http)),
        creds_(std::move(creds)),
        pool_(pool),
        cfg_(std::move(cfg)) {}

  ~VoiceInputServiceImpl() override {
    shutdownAndDrain();
  }

  void shutdownAndDrain() {
    {
      std::scoped_lock lk(mu_);
#if defined(_WIN32)
      stopWaveInLocked();
#endif
    }
    {
      std::scoped_lock nlk(notify_mu_);
      ui_notify_ = nullptr;
    }
    {
      std::scoped_lock tlk(task_mu_);
      stopping_service_ = true;
      stop_src_.request_stop();
    }
    std::unique_lock tlk(task_mu_);
    task_cv_.wait(tlk, [&]() { return active_tasks_ == 0; });
  }

  void updateConfig(VoiceRuntimeConfig next_cfg) {
    std::scoped_lock lk(mu_);
    cfg_ = std::move(next_cfg);
  }

  bool isRecording() const noexcept override { return recording_.load(std::memory_order_acquire); }
  bool isTranscribing() const noexcept override { return transcribing_.load(std::memory_order_acquire); }
  float currentInputLevel() const noexcept override { return input_level_.load(std::memory_order_relaxed); }

  std::string lastError() const override {
    std::scoped_lock lk(mu_);
    return last_err_;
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

  Result<void> startRecording() override {
#if defined(_WIN32)
    {
      std::scoped_lock lk(mu_);
      if (recording_.load(std::memory_order_acquire)) return Result<void>::success();
      stopWaveInLocked();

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

      closing_.store(false, std::memory_order_release);
      capped_.store(false, std::memory_order_release);
      input_level_.store(0.f, std::memory_order_relaxed);
      {
        std::scoped_lock plk(pcm_mu_);
        pcm_samples_.clear();
        pcm_samples_.reserve(kMaxSamples);
      }

      MMRESULT mr = waveInOpen(&hwave_, dev_id, &fmt,
                               reinterpret_cast<DWORD_PTR>(&VoiceInputServiceImpl::waveInProc),
                               reinterpret_cast<DWORD_PTR>(this),
                               CALLBACK_FUNCTION);
      if ((mr != MMSYSERR_NOERROR || !hwave_) && dev_id != WAVE_MAPPER) {
        // 若先前配置的外部麦克风已拔出，自动回退至系统默认输入设备
        mr = waveInOpen(&hwave_, WAVE_MAPPER, &fmt,
                        reinterpret_cast<DWORD_PTR>(&VoiceInputServiceImpl::waveInProc),
                        reinterpret_cast<DWORD_PTR>(this),
                        CALLBACK_FUNCTION);
      }
      if (mr != MMSYSERR_NOERROR || !hwave_) {
        last_err_ = "未检测到可用麦克风输入设备";
        return Error::make(ErrorDomain::Io, "MIC_OPEN_FAILED", last_err_);
      }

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

      last_err_.clear();
      recording_.store(true, std::memory_order_release);
      waveInStart(hwave_);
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
      if (recording_.load(std::memory_order_acquire) || hwave_) {
        stopWaveInLocked();
        last_err_.clear();
        changed = true;
      }
    }
    if (changed) {
      {
        std::scoped_lock plk(pcm_mu_);
        pcm_samples_.clear();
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
      if (!recording_.load(std::memory_order_acquire)) {
        immediate_err = Error::make(ErrorDomain::Io, "NOT_RECORDING", "当前未处于录音状态");
      } else {
        stopWaveInLocked();
        std::vector<int16_t> recorded_samples;
        {
          std::scoped_lock plk(pcm_mu_);
          recorded_samples.swap(pcm_samples_);
        }
        cfg_snap = cfg_;
        should_notify = true;
        if (recorded_samples.size() < 800) {
          last_err_ = "录音时长过短";
          immediate_err = Error::make(ErrorDomain::Io, "AUDIO_TOO_SHORT", last_err_);
        } else {
          wav_bytes = buildWavFile(reinterpret_cast<const uint8_t*>(recorded_samples.data()),
                                   static_cast<uint32_t>(recorded_samples.size() * sizeof(int16_t)));
          transcribing_.store(true, std::memory_order_release);
        }
      }
    }
    if (should_notify) notifyUi();
    if (immediate_err) {
      if (on_done) on_done(std::move(*immediate_err));
      return;
    }

    bool stopping_now = false;
    {
      std::scoped_lock tlk(task_mu_);
      if (stopping_service_) {
        stopping_now = true;
      } else {
        ++active_tasks_;
      }
    }
    if (stopping_now) {
      transcribing_.store(false, std::memory_order_release);
      notifyUi();
      if (on_done) {
        on_done(Error::make(ErrorDomain::Cancelled, "VOICE_STOPPING", "Voice plugin is shutting down"));
      }
      return;
    }

    auto self = shared_from_this();
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      {
        std::scoped_lock tlk(self->task_mu_);
        if (self->active_tasks_ > 0) --self->active_tasks_;
      }
      self->task_cv_.notify_all();
    });

    auto job = [self, g = std::move(guard), cfg_snap = std::move(cfg_snap),
                wav = std::move(wav_bytes), cb = std::move(on_done)]() {
      Result<std::string> res = self->sendTranscriptionRequest(wav, cfg_snap, self->stop_src_.get_token());
      {
        std::scoped_lock lk(self->mu_);
        self->transcribing_.store(false, std::memory_order_release);
        if (!res) self->last_err_ = res.error().message;
        else self->last_err_.clear();
      }
      if (cb) cb(std::move(res));
      if (!self->stop_src_.stop_requested()) self->notifyUi();
    };

    if (pool_) pool_->post(std::move(job));
    else job();
#else
    if (on_done) on_done(Error::make(ErrorDomain::Io, "UNSUPPORTED_OS", "Unsupported platform"));
#endif
  }

private:
  void notifyUi() {
    std::function<void()> cb;
    {
      std::scoped_lock nlk(notify_mu_);
      cb = ui_notify_;
    }
    if (cb) cb();
  }

#if defined(_WIN32)
  // WinMM 16 槽环形缓冲回调：拷贝样本并按 closing_ / 容量上限安全重排队列
  static void CALLBACK waveInProc(HWAVEIN hwi, UINT uMsg, DWORD_PTR dwInstance, DWORD_PTR dwParam1, DWORD_PTR) {
    if (uMsg != WIM_DATA || dwInstance == 0 || dwParam1 == 0) return;
    auto* self = reinterpret_cast<VoiceInputServiceImpl*>(dwInstance);
    auto* hdr = reinterpret_cast<WAVEHDR*>(dwParam1);
    const size_t sample_count = hdr->dwBytesRecorded / sizeof(int16_t);
    const bool is_closing = self->closing_.load(std::memory_order_acquire);

    bool room_left = true;
    bool just_capped = false;
    if (sample_count > 0 && hdr->lpData) {
      const auto* samples = reinterpret_cast<const int16_t*>(hdr->lpData);
      if (!is_closing) {
        double sum_sq = 0.0;
        for (size_t i = 0; i < sample_count; ++i) {
          const double norm = static_cast<double>(samples[i]) / 32768.0;
          sum_sq += norm * norm;
        }
        const double rms = std::sqrt(sum_sq / static_cast<double>(sample_count));
        self->input_level_.store(std::clamp(static_cast<float>(rms * 3.5), 0.f, 1.f), std::memory_order_relaxed);
      }
      {
        std::scoped_lock plk(self->pcm_mu_);
        const size_t cur = self->pcm_samples_.size();
        const size_t space = cur < kMaxSamples ? (kMaxSamples - cur) : 0;
        const size_t take = std::min(sample_count, space);
        if (take > 0) {
          self->pcm_samples_.insert(self->pcm_samples_.end(), samples, samples + take);
        }
        room_left = self->pcm_samples_.size() < kMaxSamples;
      }
      if (!room_left && !self->capped_.exchange(true, std::memory_order_acq_rel)) {
        just_capped = true;
        self->input_level_.store(0.f, std::memory_order_relaxed);
      }
    } else if (!is_closing) {
      self->input_level_.store(0.f, std::memory_order_relaxed);
    }

    if (!self->closing_.load(std::memory_order_acquire) &&
        self->recording_.load(std::memory_order_acquire) &&
        room_left && !self->capped_.load(std::memory_order_acquire)) {
      hdr->dwBytesRecorded = 0;
      waveInAddBuffer(hwi, hdr, sizeof(WAVEHDR));
    }

    if (just_capped) {
      if (self->pool_) {
        std::weak_ptr<VoiceInputServiceImpl> wself = self->weak_from_this();
        self->pool_->post([wself]() {
          if (auto s = wself.lock()) s->notifyUi();
        });
      } else {
        self->notifyUi();
      }
    }
  }

  // 停止 WinMM 采集：必须在 waveInReset 前置位 closing_ 阻止回调重入排队的死锁
  void stopWaveInLocked() {
    closing_.store(true, std::memory_order_release);
    recording_.store(false, std::memory_order_release);
    if (hwave_) {
      waveInStop(hwave_);
      waveInReset(hwave_);
      for (auto& h : wave_hdrs_) {
        if (h.dwFlags & WHDR_PREPARED) {
          waveInUnprepareHeader(hwave_, &h, sizeof(WAVEHDR));
        }
      }
      waveInClose(hwave_);
      hwave_ = nullptr;
    }
    wave_hdrs_.clear();
    ring_buf_.clear();
    input_level_.store(0.f, std::memory_order_relaxed);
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
    if (cfg.endpoint.empty() || !http_) {
      return Error::make(ErrorDomain::Internal, "NO_ASR_ENDPOINT", "请先在语音输入插件设置中配置 ASR 转写端点 URL");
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
    if (!cfg.cred_ref.empty() && creds_) {
      if (auto tok = creds_->resolve(cfg.cred_ref); tok && tok.value().has_value() && !tok.value()->secret.empty()) {
        req.headers.emplace_back("Authorization", "Bearer " + std::string(tok.value()->secret.expose()));
      }
    }

    auto res = http_->sendBuffered(req, stop, 256u * 1024u);
    if (!res) return res.error();
    if (res.value().first.status_code >= 400) {
      return Error::make(ErrorDomain::Network, "ASR_HTTP_ERROR",
                         "ASR HTTP " + std::to_string(res.value().first.status_code) + ": " + res.value().second);
    }
    try {
      auto j = nlohmann::json::parse(res.value().second);
      if (j.is_object() && j.contains("text") && j["text"].is_string()) {
        return j["text"].get<std::string>();
      }
    } catch (...) {
    }
    return res.value().second;
  }

  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<compat::CredentialStore> creds_;
  [[maybe_unused]] ThreadPool* pool_ = nullptr;
  VoiceRuntimeConfig cfg_;

  mutable std::mutex task_mu_;
  std::condition_variable task_cv_;
  std::stop_source stop_src_;
  bool stopping_service_ = false;
  size_t active_tasks_ = 0;

  mutable std::mutex mu_;
  mutable std::mutex pcm_mu_;
  mutable std::mutex notify_mu_;
  std::atomic<bool> recording_{false};
  std::atomic<bool> transcribing_{false};
  std::atomic<bool> closing_{false};
  std::atomic<bool> capped_{false};
  std::atomic<float> input_level_{0.f};
  std::string last_err_;
  std::function<void()> ui_notify_;
#if defined(_WIN32)
  HWAVEIN hwave_ = nullptr;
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
    svc_ = std::make_shared<VoiceInputServiceImpl>(
        ctx.httpPtr(), ctx.credentialStorePtr(), ctx.threadPool(), parseVoiceConfig(ctx.config()));
    auto svc_ref = svc_;
    ctx.defer([svc_ref]() { svc_ref->shutdownAndDrain(); });
    ctx.provideService<VoiceInputService>(svc_);
    return Result<void>::success();
  }

private:
  std::shared_ptr<VoiceInputServiceImpl> svc_;
};

constexpr const char* kVoiceDetailZh = R"MD(## 功能说明

在对话输入框右侧提供原生麦克风语音输入按钮，支持使用本机 **SenseVoice**（或任意兼容 OpenAI `/v1/audio/transcriptions` 的服务）将录音实时转写为输入草稿：

- **长达 120 秒连续录音与实时电平**：采用 16kHz 单声道 PCM 采集，支持输入设备选择、实时音量波形反馈与中途取消录音。
- **多语种识别提示**：支持自动检测（`auto`）或指定中文、英文、粤语、日语、韩语、西班牙语、法语、德语、俄语、葡萄牙语等识别语种。
)MD";

constexpr const char* kVoiceDetailEn = R"MD(## Overview

Adds a native microphone dictation button to the composer, transcribing up to 120 seconds of audio locally with **SenseVoice** (or any OpenAI-compatible `/v1/audio/transcriptions` endpoint):

- **Device selection & live level meter**: Enumerates Windows audio input devices, reports normalized real-time RMS input levels, and supports cancelling an active recording without transcribing.
- **Language hint**: Supports automatic language detection (`auto`) or explicit `zh`, `en`, `yue`, `ja`, `es`, `fr`, `de`, `ru`, `pt`, and `ko` hints.
)MD";

}  // namespace

void registerVoiceInputPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "voice-input";
  m.package_name = "@deepseek-ai/dsh-experimental-voice-input-bundle";
  m.name_zh = "语音输入";
  m.name_en = "Voice input";
  m.desc_zh = "在本机使用 SenseVoice 转写录音，首次使用需安装依赖。";
  m.desc_en = "Transcribe recordings locally with SenseVoice; first use requires installing dependencies.";
  m.detail_zh = kVoiceDetailZh;
  m.detail_en = kVoiceDetailEn;
  m.icon = "mic";
  m.experimental = true;
  m.listed_by_default = true;
  m.default_enabled = false;

  ConfigFieldSpec lang_spec;
  lang_spec.key = "language";
  lang_spec.title_zh = "识别语言";
  lang_spec.title_en = "Recognition Language";
  lang_spec.desc_zh = "选择自动语种检测或指定目标说话语种";
  lang_spec.desc_en = "Automatic detection or explicit spoken language hint";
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
      std::move(lang_spec),
      std::move(dev_spec),
      {"asr_endpoint", "语音转写 API 地址", "ASR Endpoint URL",
       "兼容 OpenAI /v1/audio/transcriptions 的本机 SenseVoice 或远端转写地址",
       "Local SenseVoice or OpenAI-compatible /v1/audio/transcriptions URL", ConfigFieldKind::String,
       "http://127.0.0.1:8000/v1/audio/transcriptions", 0, 0, {}},
      {"asr_model", "转写模型名称", "ASR Model Name", "例如 sensevoice-small 或 whisper-1",
       "ASR model identifier", ConfigFieldKind::String, "sensevoice-small", 0, 0, {}},
      {"api_key_ref", "可选凭据引用名", "Credential Reference", "使用需鉴权端点时填入凭据管理器中的密钥引用名",
       "Optional credential store reference name", ConfigFieldKind::SecretRef, "", 0, 0, {}},
  };
  m.declared_components = {
      {"service", "speech-to-text-sensevoice", "Local SenseVoice / WinMM 16kHz audio capture & transcription", true, false, "本机 SenseVoice 与 WinMM 16kHz 音频采集转写服务"},
      {"service", "ui-voice-input", "Composer microphone recording & dictation control", true, false, "输入框麦克风录音与语音听写控件"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<VoiceInputPlugin>(); });
}

}  // namespace dsh::plugin
