#include "plugin/desktop/audio/deepseek_audio_client.h"
#include "plugin/desktop/audio/pcm_audio_player.h"
#include "plugin/desktop/desktop_registrars.h"
#include "plugin/services/read_aloud_service.h"

#include "llm/types.h"
#include "plugin/desktop/read_aloud_internal.h"


#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace dsh::plugin {

namespace {
using namespace read_aloud_detail;


struct CachedAudioAuth {
  bool ready = false;
  bool has_account = false;
  bool has_api_key = false;
  bool operator==(const CachedAudioAuth&) const = default;
};

constexpr auto kAuthCacheTtl = std::chrono::seconds(5);

// 云端语音朗读服务实现（按需低水位拉流 + 30s 分段 + 断点续播 + 音色试听）
class ReadAloudServiceImpl final : public ReadAloudService,
                                   public std::enable_shared_from_this<ReadAloudServiceImpl> {
public:
  ReadAloudServiceImpl(audio::DeepSeekAudioDeps deps, ThreadPool* pool, std::string voice)
      : deps_(std::move(deps)), pool_(pool), configured_voice_(normalizeVoice(voice)) {}

  ~ReadAloudServiceImpl() override { shutdownAndDrain(); }

  void shutdownAndDrain() {
    { std::scoped_lock tlk(task_mu_); stopping_service_ = true; }
    { std::scoped_lock nlk(notify_mu_); ui_notify_ = nullptr; }
    {
      std::scoped_lock plk(player_op_mu_);
      std::shared_ptr<std::stop_source> prev_stop;
      {
        std::scoped_lock lk(mu_);
        ++run_gen_;
        prev_stop = std::move(active_stop_);
        failed_resume_.reset();
        resetStateLocked(ReadAloudPhase::Idle);
      }
      if (prev_stop) prev_stop->request_stop();
      player_.stopImmediate();
    }
    std::unique_lock tlk(task_mu_);
    task_cv_.wait(tlk, [&]() { return active_tasks_ == 0; });
  }

  void updateVoice(std::string_view voice) {
    {
      std::scoped_lock lk(mu_);
      configured_voice_ = normalizeVoice(voice);
      if (phase_ == ReadAloudPhase::Idle) active_voice_ = configured_voice_;
    }
    invalidateAuthCache();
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
      if (changed && !isStoppingService()) notifyUi();
      return;
    }
    bool can_run = false;
    {
      std::scoped_lock tlk(task_mu_);
      if (!stopping_service_) {
        ++active_tasks_;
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
        if (self->active_tasks_ > 0) --self->active_tasks_;
      }
      self->task_cv_.notify_all();
    });
    pool_->post([guard = std::move(guard), self]() {
      if (self->isStoppingService()) return;
      const auto auth = audio::probeDeepSeekAudioAuth(self->deps_);
      const bool changed = self->commitAuthProbe(auth);
      if (changed && !self->isStoppingService()) self->notifyUi();
    });
  }

  ReadAloudSnapshot snapshot() const override {
    ReadAloudSnapshot snap;
    {
      std::scoped_lock lk(mu_);
      snap.phase = phase_; snap.session_id = session_id_; snap.message_id = message_id_;
      snap.voice = active_voice_.empty() ? configured_voice_ : active_voice_;
      snap.sampling = sampling_; snap.current_segment = current_segment_; snap.total_segments = total_segments_;
      snap.error_code = error_code_; snap.error_message = error_message_;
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
    snap.ready = auth_snap.ready;
    snap.has_account = auth_snap.has_account;
    snap.has_api_key = auth_snap.has_api_key;
    return snap;
  }

  void toggleReadMessage(std::string_view session_id,
                         std::string_view message_id,
                         std::string_view markdown_text) override {
    std::shared_ptr<std::stop_source> prev_stop, next_stop;
    uint64_t gen = 0, audio_gen = 0;
    std::vector<std::string> segments;
    int start_index = 0;
    std::string voice;
    bool skip_dispatch = false;

    if (isStoppingService()) return;
    {
      // 串行化状态切换与底层播放器 stopImmediate / beginSession，杜绝并发切段交叉重置音频队列
      std::scoped_lock plk(player_op_mu_);
      if (isStoppingService()) return;
      {
        std::scoped_lock lk(mu_);
        const bool same_active =
            !sampling_ && (phase_ == ReadAloudPhase::Loading || phase_ == ReadAloudPhase::Playing) &&
            session_id_ == session_id && message_id_ == message_id;
        prev_stop = std::move(active_stop_);
        ++run_gen_;
        if (same_active) {
          resetStateLocked(ReadAloudPhase::Idle);
          skip_dispatch = true;
        } else {
          voice = configured_voice_;
          // 命中可恢复错误断点且音色未变时，直接从失败段落续播
          if (failed_resume_ && failed_resume_->session_id == session_id &&
              failed_resume_->message_id == message_id && failed_resume_->voice == voice &&
              failed_resume_->failed_segment >= 0 &&
              static_cast<size_t>(failed_resume_->failed_segment) < failed_resume_->segments.size()) {
            segments = std::move(failed_resume_->segments);
            start_index = failed_resume_->failed_segment;
            failed_resume_.reset();
          } else {
            failed_resume_.reset();
            segments = splitIntoSpeechSegments(extractSpeechText(markdown_text));
          }
          if (segments.empty()) {
            resetStateLocked(ReadAloudPhase::Error);
            session_id_ = std::string(session_id); message_id_ = std::string(message_id);
            active_voice_ = voice; error_code_ = "no-text"; error_message_ = "该消息没有可朗读的文本内容";
            skip_dispatch = true;
          } else {
            gen = run_gen_;
            next_stop = std::make_shared<std::stop_source>(); active_stop_ = next_stop;
            phase_ = ReadAloudPhase::Loading; sampling_ = false;
            session_id_ = std::string(session_id); message_id_ = std::string(message_id);
            active_voice_ = voice; current_segment_ = start_index + 1;
            total_segments_ = static_cast<int>(segments.size());
            error_code_.clear(); error_message_.clear();
          }
        }
      }
      if (prev_stop) prev_stop->request_stop();
      player_.stopImmediate();
      if (!skip_dispatch) {
        audio_gen = player_.beginSession();
        if (!isCurrentRun(gen, next_stop->get_token())) {
          player_.stopImmediate(audio_gen);
          return;
        }
      }
    }
    notifyUi();
    if (skip_dispatch) return;

    dispatchWorker([self = shared_from_this(), gen, audio_gen, stop_src = std::move(next_stop),
                    sid = std::string(session_id), mid = std::string(message_id),
                    voice = std::move(voice), segments = std::move(segments), start_index]() mutable {
      self->runReadLoop(gen, audio_gen, stop_src->get_token(), std::move(sid), std::move(mid),
                        std::move(voice), std::move(segments), start_index);
    });
  }

  void toggleVoiceSample(std::string_view voice, bool english_ui) override {
    if (isStoppingService()) return;
    const std::string target_voice = voice.empty() ? configuredVoiceSnapshot() : normalizeVoice(voice);
    std::shared_ptr<std::stop_source> prev_stop, next_stop;
    uint64_t gen = 0, audio_gen = 0;
    bool stop_only = false;

    {
      std::scoped_lock plk(player_op_mu_);
      if (isStoppingService()) return;
      {
        std::scoped_lock lk(mu_);
        const bool same_sample =
            sampling_ && (phase_ == ReadAloudPhase::Loading || phase_ == ReadAloudPhase::Playing) &&
            active_voice_ == target_voice;
        prev_stop = std::move(active_stop_);
        ++run_gen_;
        if (same_sample) {
          resetStateLocked(ReadAloudPhase::Idle);
          stop_only = true;
        } else {
          gen = run_gen_;
          next_stop = std::make_shared<std::stop_source>(); active_stop_ = next_stop;
          phase_ = ReadAloudPhase::Loading; sampling_ = true;
          session_id_.clear(); message_id_.clear();
          active_voice_ = target_voice; current_segment_ = 1; total_segments_ = 1;
          error_code_.clear(); error_message_.clear();
        }
      }
      if (prev_stop) prev_stop->request_stop();
      player_.stopImmediate();
      if (!stop_only) {
        audio_gen = player_.beginSession();
        if (!isCurrentRun(gen, next_stop->get_token())) {
          player_.stopImmediate(audio_gen);
          return;
        }
      }
    }
    notifyUi();
    if (stop_only) return;

    std::string sample_text(english_ui ? kSampleTextEn : kSampleTextZh);
    dispatchWorker([self = shared_from_this(), gen, audio_gen, stop_src = std::move(next_stop),
                    target_voice, sample_text = std::move(sample_text)]() mutable {
      self->runSampleLoop(gen, audio_gen, stop_src->get_token(), target_voice, sample_text);
    });
  }

  void stop() override {
    bool changed = false;
    {
      std::scoped_lock plk(player_op_mu_);
      std::shared_ptr<std::stop_source> prev_stop;
      {
        std::scoped_lock lk(mu_);
        if (active_stop_ || phase_ != ReadAloudPhase::Idle || sampling_) {
          prev_stop = std::move(active_stop_);
          ++run_gen_;
          resetStateLocked(ReadAloudPhase::Idle);
          changed = true;
        }
      }
      if (prev_stop) prev_stop->request_stop();
      if (changed) player_.stopImmediate();
    }
    if (changed) notifyUi();
  }

  void onSessionChanged(std::string_view active_session_id) override {
    bool need_stop = false;
    {
      std::scoped_lock plk(player_op_mu_);
      std::shared_ptr<std::stop_source> prev_stop;
      {
        std::scoped_lock lk(mu_);
        if (failed_resume_ && failed_resume_->session_id != active_session_id) failed_resume_.reset();
        if (sampling_ || (!session_id_.empty() && session_id_ != active_session_id && phase_ != ReadAloudPhase::Idle)) {
          prev_stop = std::move(active_stop_);
          ++run_gen_;
          resetStateLocked(ReadAloudPhase::Idle);
          need_stop = true;
        }
      }
      if (prev_stop) prev_stop->request_stop();
      if (need_stop) player_.stopImmediate();
    }
    if (need_stop) notifyUi();
  }

  void setUiNotify(std::function<void()> cb) override { std::scoped_lock nlk(notify_mu_); ui_notify_ = std::move(cb); }

private:
  struct ResumePoint { std::string session_id, message_id, voice; std::vector<std::string> segments; int failed_segment = 0; };
  bool commitAuthProbe(const audio::DeepSeekAudioAuth& auth) const {
    const CachedAudioAuth next{auth.ready(), auth.has_account, auth.has_api_key};
    std::scoped_lock alk(auth_mu_);
    const bool changed = (cached_auth_ != next);
    cached_auth_ = next;
    auth_initialized_ = true;
    last_auth_probe_ = std::chrono::steady_clock::now();
    return changed;
  }
  std::string configuredVoiceSnapshot() const { std::scoped_lock lk(mu_); return configured_voice_; }
  void resetStateLocked(ReadAloudPhase next_phase) {
    phase_ = next_phase; sampling_ = false; session_id_.clear(); message_id_.clear();
    active_voice_ = configured_voice_; current_segment_ = 0; total_segments_ = 0;
    error_code_.clear(); error_message_.clear();
  }
  void notifyUi() const {
    std::function<void()> cb;
    { std::scoped_lock nlk(notify_mu_); cb = ui_notify_; }
    if (cb) cb();
  }
  bool isStoppingService() const { std::scoped_lock tlk(task_mu_); return stopping_service_; }
  bool isCurrentRun(uint64_t gen, std::stop_token stop) const {
    if (stop.stop_requested() || isStoppingService()) return false;
    std::scoped_lock lk(mu_);
    return run_gen_ == gen;
  }

  void dispatchWorker(std::function<void()> fn) {
    {
      std::scoped_lock tlk(task_mu_);
      if (stopping_service_) return;
      ++active_tasks_;
    }
    auto self = shared_from_this();
    // 在投递前创建 RAII 递减守卫并由闭包捕获，确保线程池停机丢弃任务时仍可唤醒排空等待
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      { std::scoped_lock tlk(self->task_mu_); if (self->active_tasks_ > 0) --self->active_tasks_; }
      self->task_cv_.notify_all();
    });
    auto wrapped = [guard = std::move(guard), fn = std::move(fn)]() mutable {
      if (fn) fn();
    };
    if (pool_) pool_->post(std::move(wrapped));
    else std::thread(std::move(wrapped)).detach();
  }

  Result<void> synthesizeAndEnqueue(uint64_t gen, uint64_t audio_gen, std::stop_token stop,
                                    std::string_view text, std::string_view voice) {
    const auto auth = audio::probeDeepSeekAudioAuth(deps_);
    (void)commitAuthProbe(auth);
    std::optional<Error> player_err;
    auto res = audio::synthesizeViaDeepSeekTts(
        deps_, auth, text, voice,
        [&](std::span<const uint8_t> pcm_chunk) -> bool {
          if (!isCurrentRun(gen, stop)) return false;
          if (auto enq = player_.enqueuePcm(audio_gen, pcm_chunk); !enq) {
            player_err = std::move(enq.error());
            return false;
          }
          bool became_playing = false;
          {
            std::scoped_lock lk(mu_);
            if (run_gen_ != gen) return false;
            if (phase_ != ReadAloudPhase::Playing) {
              phase_ = ReadAloudPhase::Playing;
              became_playing = true;
            }
          }
          if (became_playing) notifyUi();
          return true;
        },
        stop);
    if (player_err) return std::move(*player_err);
    return res;
  }

  // 按需低水位分段朗读主循环：仅当待播音频 <= 15s 时请求下一段，早停绝不继续请求
  void runReadLoop(uint64_t gen, uint64_t audio_gen, std::stop_token stop,
                   std::string session_id, std::string message_id,
                   std::string voice, std::vector<std::string> segments, int start_index) {
    std::optional<Error> failed_err;
    int failed_idx = -1;

    for (size_t idx = static_cast<size_t>(start_index); idx < segments.size(); ++idx) {
      if (idx > static_cast<size_t>(start_index)) player_.waitForQueuedBelow(kDispatchBelowSeconds, stop, audio_gen);
      if (!isCurrentRun(gen, stop)) return;
      {
        std::scoped_lock lk(mu_);
        if (run_gen_ != gen) return;
        current_segment_ = static_cast<int>(idx) + 1;
        if (player_.queuedSeconds() <= 0.05) phase_ = ReadAloudPhase::Loading;
      }
      notifyUi();
      auto res = synthesizeAndEnqueue(gen, audio_gen, stop, segments[idx], voice);
      if (!isCurrentRun(gen, stop)) return;
      if (!res) { failed_err = std::move(res.error()); failed_idx = static_cast<int>(idx); break; }
    }
    // 等待已入队的音频播完再结束或上报错误
    player_.markEndOfStream(audio_gen);
    player_.waitForDrain(stop, audio_gen);
    if (!isCurrentRun(gen, stop)) return;
    {
      std::scoped_lock lk(mu_);
      if (run_gen_ != gen) return;
      active_stop_.reset();
      if (failed_err) {
        if (failed_idx >= 0 && isRecoverableTtsError(failed_err->code)) {
          failed_resume_ = ResumePoint{session_id, message_id, voice, std::move(segments), failed_idx};
        }
        phase_ = ReadAloudPhase::Error; error_code_ = failed_err->code; error_message_ = failed_err->message;
      } else {
        resetStateLocked(ReadAloudPhase::Idle);
      }
    }
    notifyUi();
  }

  void runSampleLoop(uint64_t gen, uint64_t audio_gen, std::stop_token stop,
                     const std::string& voice, const std::string& sample_text) {
    auto res = synthesizeAndEnqueue(gen, audio_gen, stop, sample_text, voice);
    if (!isCurrentRun(gen, stop)) return;
    player_.markEndOfStream(audio_gen);
    player_.waitForDrain(stop, audio_gen);
    if (!isCurrentRun(gen, stop)) return;
    {
      std::scoped_lock lk(mu_);
      if (run_gen_ != gen) return;
      active_stop_.reset();
      if (!res) {
        phase_ = ReadAloudPhase::Error; sampling_ = true;
        error_code_ = res.error().code; error_message_ = res.error().message;
      } else {
        resetStateLocked(ReadAloudPhase::Idle);
      }
    }
    notifyUi();
  }

  audio::DeepSeekAudioDeps deps_;
  ThreadPool* pool_ = nullptr;
  audio::PcmAudioPlayer player_;
  mutable std::mutex task_mu_;
  mutable std::condition_variable task_cv_;
  bool stopping_service_ = false;
  mutable size_t active_tasks_ = 0;
  mutable std::mutex auth_mu_;
  mutable CachedAudioAuth cached_auth_;
  mutable bool auth_initialized_ = false;
  mutable bool auth_dirty_ = true;
  mutable bool auth_refreshing_ = false;
  mutable std::chrono::steady_clock::time_point last_auth_probe_{};
  mutable std::mutex player_op_mu_, mu_, notify_mu_;
  uint64_t run_gen_ = 0;
  std::shared_ptr<std::stop_source> active_stop_;
  std::string configured_voice_ = "stella", active_voice_ = "stella";
  ReadAloudPhase phase_ = ReadAloudPhase::Idle;
  bool sampling_ = false;
  std::string session_id_, message_id_, error_code_, error_message_;
  int current_segment_ = 0, total_segments_ = 0;
  std::optional<ResumePoint> failed_resume_;
  std::function<void()> ui_notify_;
};

class ReadAloudPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (svc_) svc_->updateVoice(llm::jsonStrOr(new_config, "voice", "stella"));
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    audio::DeepSeekAudioDeps deps{ctx.httpPtr(), ctx.credentialStorePtr(), ctx.providersPtr()};
    svc_ = std::make_shared<ReadAloudServiceImpl>(
        std::move(deps), ctx.threadPool(), llm::jsonStrOr(ctx.config(), "voice", "stella"));
    svc_->refreshAuthAsync(true);
    auto svc_ref = svc_;
    ctx.defer([svc_ref]() { svc_ref->shutdownAndDrain(); });
    ctx.provideService<ReadAloudService>(svc_);
    return Result<void>::success();
  }

private:
  std::shared_ptr<ReadAloudServiceImpl> svc_;
};

constexpr const char* kReadAloudDetailZh = R"MD(## 功能说明

在助手回复下方操作栏提供原生语音朗读按钮，使用 **DeepSeek 云端语音合成（24kHz PCM 流式）** 将回复逐段朗读，按字符计费：

- **开箱即用凭据**：已登录 DeepSeek 账号或配置 `DEEPSEEK_API_KEY` 即可直接使用，优先使用账号登录态。
- **智能清洗与按需分段**：自动过滤代码块、表格、块级公式、图片与 HTML，按约 30 秒语速分句分段，仅在待播缓冲低于 15 秒时拉取下一段，中途停止绝不继续请求后续段落。
- **断点续播与音色试听**：遇到临时限流或超时后再次点击可从中断段续播；支持在设置中切换并试听 **海星（女声）** 与 **暗潮（男声）**。
)MD";

constexpr const char* kReadAloudDetailEn = R"MD(## Overview

Adds a native Read Aloud action to assistant replies, streaming 24 kHz mono PCM from **DeepSeek Cloud Speech Synthesis** (billed per character):

- **Account & API key ready**: Works automatically with a DeepSeek account sign-in (preferred) or `DEEPSEEK_API_KEY`.
- **Markdown cleanup & paced streaming**: Strips fenced code blocks, tables, block math, images, and HTML; segments prose into ~30-second chunks and fetches the next segment only when less than 15 seconds of buffered audio remain.
- **Resume & voice audition**: Automatically resumes from the failed segment after transient rate-limit or timeout errors, and supports auditioning **Stella (Female)** and **Tide (Male)** voices.
)MD";

}  // namespace

void registerReadAloudPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "read-aloud";
  m.package_name = "@deepseek-ai/dsh-read-aloud-bundle";
  m.name_zh = "语音朗读"; m.name_en = "Read aloud";
  m.desc_zh = "登录 DeepSeek 账号或配置 API Key 后，朗读助手回复。使用 DeepSeek 云端语音合成，按字符计费。";
  m.desc_en = "Read assistant replies aloud with DeepSeek cloud speech synthesis through a DeepSeek account or API key. Synthesis is billed per character.";
  m.detail_zh = kReadAloudDetailZh; m.detail_en = kReadAloudDetailEn;
  m.icon = "volume"; m.experimental = true; m.listed_by_default = true; m.default_enabled = false;

  ConfigFieldSpec voice_spec;
  voice_spec.key = "voice"; voice_spec.kind = ConfigFieldKind::Select; voice_spec.default_value = "stella";
  voice_spec.title_zh = "朗读音色"; voice_spec.title_en = "Voice";
  voice_spec.desc_zh = "选择 DeepSeek 云端语音合成音色";
  voice_spec.desc_en = "Choose the voice used for DeepSeek cloud speech synthesis";
  voice_spec.options = {{"stella", "海星（女声）"}, {"tide", "暗潮（男声）"}};
  voice_spec.options_en = {{"stella", "Stella (Female)"}, {"tide", "Tide (Male)"}};
  m.config_schema = {std::move(voice_spec)};
  m.declared_components = {
      {"service", "text-to-speech-deepseek", "DeepSeek cloud speech synthesis (24kHz PCM streaming)", true, false, "DeepSeek 云端语音合成服务（24kHz PCM 流式）"},
      {"service", "ui-read-aloud", "Assistant reply read-aloud control & voice audition", true, false, "助手回复朗读控制与音色试听"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ReadAloudPlugin>(); });
}

}  // namespace dsh::plugin
