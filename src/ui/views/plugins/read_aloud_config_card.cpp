#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"
#include "el/gfx/svg_doc.h"
#include "plugin/services/read_aloud_service.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

struct ReadAloudDraft {
  std::string sig;
  std::string voice = "stella";
  std::unordered_set<std::string> reset_keys;
};

constexpr std::string_view kSpeakerOutlineSvg =
    R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><polygon points="11 5 6 9 2 9 2 15 6 15 11 19 11 5"/><path d="M15.54 8.46a5 5 0 0 1 0 7.07"/><path d="M19.07 4.93a10 10 0 0 1 0 14.14"/></svg>)";

void paintSampleSpeaker(el::Color col, float size) {
  el::ui::PaintBoxProps pb;
  pb.paint = [col](el::Canvas& cv, const el::Rect& r) {
    static const el::SvgDocument doc = []() {
      el::SvgDocument d;
      el::SvgDocument::parse(kSpeakerOutlineSvg, &d);
      return d;
    }();
    doc.paint(cv, r, col, true);
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

// 渲染试听按钮内动态波形（加载中脉冲点 / 播放中 3 柱动态波形，纯绘制期推进）
void renderSampleWaveGlyph(bool loading, el::Color col, float size) {
  auto tick = usePaintTick();
  el::ui::PaintBoxProps pb;
  pb.paint = [loading, col, tick](el::Canvas& cv, const el::Rect& r) {
    const bool reduced = el::isReducedMotion();
    const double t = reduced ? 0.0 : (el::animationNowMs() * 0.001);
    if (loading) {
      constexpr int kDots = 3;
      constexpr float kDot = 2.6f;
      constexpr float kGap = 2.4f;
      const float total_w = kDots * kDot + (kDots - 1) * kGap;
      const float x0 = r.x + (r.w - total_w) * 0.5f;
      const float cy = r.y + r.h * 0.5f;
      for (int i = 0; i < kDots; ++i) {
        const float wave = reduced ? 0.65f : (0.35f + 0.65f * (0.5f + 0.5f * std::sin(static_cast<float>(t * 6.0 - i * 1.1))));
        cv.fillRoundRect(el::Rect{x0 + i * (kDot + kGap), cy - kDot * 0.5f, kDot, kDot}, kDot * 0.5f, col.withAlpha(wave));
      }
    } else {
      constexpr int kBars = 3;
      constexpr float kBarW = 2.2f;
      constexpr float kGap = 2.4f;
      const float total_w = kBars * kBarW + (kBars - 1) * kGap;
      const float x0 = r.x + (r.w - total_w) * 0.5f;
      static constexpr float kBase[3] = {0.48f, 0.92f, 0.62f};
      for (int i = 0; i < kBars; ++i) {
        const float amp = reduced
            ? kBase[i]
            : (0.28f + 0.72f * std::abs(std::sin(static_cast<float>(t * 7.2 + i * 1.35))));
        const float bh = std::max(3.5f, (r.h - 2.f) * amp);
        cv.fillRoundRect(el::Rect{x0 + i * (kBarW + kGap), r.y + (r.h - bh) * 0.5f, kBarW, bh}, 1.1f, col);
      }
    }
    if (!reduced) schedulePaintTick(tick, r, 2.f, 1.0 / 30.0);
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

std::wstring_view localizeSampleError(const std::shared_ptr<AppController>& ctrl,
                                      std::string_view code,
                                      std::string_view fallback_msg) {
  if (code == "sign-in-required" || code == "api-key-invalid" || code == "quota-exceeded") {
    return ctrl->tr(L"试听失败，请检查 DeepSeek 账号登录、API Key 或账户余额。",
                    L"The sample could not be played. Check your DeepSeek sign-in, API key, or balance.");
  }
  if (!fallback_msg.empty()) return {};
  return ctrl->tr(L"试听失败，语音合成服务暂时不可用。",
                  L"The sample could not be played. Speech synthesis is unavailable right now.");
}

}  // namespace

void renderReadAloudConfigCard(const std::shared_ptr<AppController>& ctrl,
                               const plugin::PluginRuntimeInfo& p,
                               const DshPalette& pal) {
  el::ui::Key(pluginFormKeyHash("custom_card:read-aloud"), [&]() {
    auto draft_st = el::ui::UseState(ReadAloudDraft{});
    const bool en = ctrl->isEnglish();
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    // 离开详情页自动停止音色试听并清理试听错误态
    el::ui::UseEffectCleanup(0u, [weak_ctrl = std::weak_ptr<AppController>(ctrl)]() {
      return [weak_ctrl]() {
        if (auto c = weak_ctrl.lock()) {
          if (auto s = c->pluginManager().services().get<plugin::ReadAloudService>()) {
            const auto st = s->snapshot();
            if (st.sampling) s->stop();
          }
        }
      };
    });

    std::string eff_voice = pluginCfgStr(p, "voice", "stella");
    if (eff_voice != "tide") eff_voice = "stella";

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.voice = eff_voice;
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    auto svc = ctrl->pluginManager().services().get<plugin::ReadAloudService>();
    const plugin::ReadAloudSnapshot ra_snap = svc ? svc->snapshot() : plugin::ReadAloudSnapshot{};

    const bool has_account = svc ? ra_snap.has_account : ctrl->accountSnapshot().signed_in;
    const bool has_api_key = svc ? ra_snap.has_api_key : ctrl->hasCredentialRef("DEEPSEEK_API_KEY");
    const bool cred_ready = svc ? ra_snap.ready : (has_account || has_api_key);
    const bool sampling_loading = svc && ra_snap.sampling && ra_snap.phase == plugin::ReadAloudPhase::Loading;
    const bool sampling_playing = svc && ra_snap.sampling && ra_snap.phase == plugin::ReadAloudPhase::Playing;
    const bool sampling_active = sampling_loading || sampling_playing;

    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st, svc](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "voice") {
        if (svc && svc->snapshot().sampling) svc->stop();
        d.voice = "stella";
      }
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    if (snap.reset_keys.contains("voice") && isPluginFieldOverridden(p, "voice")) {
      dirty = true;
      patch["voice"] = nullptr;
    } else if (!snap.reset_keys.contains("voice") && snap.voice != eff_voice) {
      dirty = true;
      patch["voice"] = snap.voice;
    }

    static const std::vector<el::ui::SelectOption> kVoiceZh = {
        {L"海星（女声）", L"stella"},
        {L"暗潮（男声）", L"tide"},
    };
    static const std::vector<el::ui::SelectOption> kVoiceEn = {
        {L"Stella (female)", L"stella"},
        {L"Tide (male)", L"tide"},
    };

    auto onDiscard = [draft_st, svc, cur_sig, eff_voice]() mutable {
      auto d = draft_st.peek();
      if (d.voice != eff_voice && svc && svc->snapshot().sampling) svc->stop();
      d.sig = cur_sig;
      d.voice = eff_voice;
      d.reset_keys.clear();
      draft_st.set(std::move(d));
    };

    fx.frame(dirty, true,
             [ctrl, patch]() mutable { ctrl->savePluginConfig("read-aloud", std::move(patch)); },
             [&]() {
      // 1) 凭据就绪状态横幅
      el::ui::Key(pluginFormKeyHash("read_aloud:cred_banner"), [&]() {
        fx.subPanel(10.f, [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
            renderPluginStateDot(cred_ready ? pal.success : pal.warning, 8.f);
            renderPluginFormText(
                cred_ready
                    ? ctrl->tr(L"云端语音合成已就绪", L"Cloud speech synthesis is ready")
                    : ctrl->tr(L"登录 DeepSeek 账号或配置 API Key 后，回复下方会显示朗读按钮",
                               L"Sign in to DeepSeek or configure an API key to show the Read aloud button under replies"),
                13.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
            if (has_account) {
              renderPluginStatusTag(ctrl->tr(L"已登录账号", L"Account signed in"), PluginTagTone::Success, pal);
            }
            if (has_api_key) {
              renderPluginStatusTag(L"API Key", PluginTagTone::Success, pal);
            }
          });

          if (!cred_ready) {
            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              renderPrimaryActionBtn(pal, ctrl->tr(L"登录 DeepSeek", L"Sign in to DeepSeek"), false,
                                     [ctrl]() { ctrl->openAccountSignInModal(true); });
              renderSecondaryOutlineBtn(pal, ctrl->tr(L"前往模型设置", L"Open Models settings"), true, false,
                                        [ctrl]() { ctrl->openSettings(SettingsSection::Models); });
            });
          }
        });
      });

      // 2) 音色选择 + 带动态波形的试听按钮
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
        fx.headRow("voice", ctrl->tr(L"音色", L"Voice"));
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
          el::ui::Key(pluginFormKeyHash("read_aloud:voice_sel"), [&]() {
            el::ui::SelectProps sp;
            sp.options = en ? &kVoiceEn : &kVoiceZh;
            sp.value = utf::utf8ToWide(snap.voice);
            sp.onChange = [draft_st, svc](std::wstring v) mutable {
              if (svc && svc->snapshot().sampling) svc->stop();
              auto d = draft_st.peek();
              d.voice = utf::wideToUtf8(v);
              d.reset_keys.erase("voice");
              draft_st.set(std::move(d));
            };
            el::ui::Select(sp, el::Mod().growWeight(1.f));
          });

          const bool sample_disabled = !svc || !cred_ready;
          el::ui::Key(pluginFormKeyHash("read_aloud:sample_btn"), [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fixedHeight(32.f)
                    .padding(12.f, 0.f)
                    .gapSize(6.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center)
                    .opacity(sample_disabled ? 0.45f : 1.f)
                    .cursorShape(sample_disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
                sampling_active ? pal.accent_soft : pal.bg_elevated,
                sample_disabled ? (sampling_active ? pal.accent_soft : pal.bg_elevated)
                                : (sampling_active ? pal.accent_soft.mix(pal.accent, 0.10f) : pal.bg_hover),
                8.f,
                sampling_active ? pal.accent : pal.border_card,
                1.f,
                sample_disabled
                    ? el::EventFn{}
                    : el::ui::makeClickHandler([svc, voice = snap.voice, en]() {
                        if (svc) svc->toggleVoiceSample(voice, en);
                      }),
                [&]() {
                  if (sampling_active) {
                    renderSampleWaveGlyph(sampling_loading, pal.accent, 14.f);
                  } else {
                    paintSampleSpeaker(pal.text_secondary, 14.f);
                  }
                  renderPluginFormText(
                      sampling_active ? ctrl->tr(L"停止试听", L"Stop") : ctrl->tr(L"试听", L"Listen"),
                      12.5f, 500, sampling_active ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary);
                },
                el::Color(0u), false, sample_disabled);
          });
        });

        if (!svc) {
          renderFieldHint(ctrl->tr(L"请先开启朗读插件以试听音色并在助手回复下方显示朗读按钮。",
                                   L"Enable Read aloud to audition voices and show the Read aloud button under replies."));
        } else if (ra_snap.sampling && ra_snap.phase == plugin::ReadAloudPhase::Error) {
          const std::wstring_view mapped = localizeSampleError(ctrl, ra_snap.error_code, ra_snap.error_message);
          const std::wstring err_w = !mapped.empty() ? std::wstring(mapped) : utf::utf8ToWide(ra_snap.error_message);
          renderFieldHint(err_w, true);
        }
      });

      fx.divider();

      // 3) 计费说明、支持 10 语种说明与官方文档链接
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        renderFieldHint(ctrl->tr(
            L"朗读使用 DeepSeek 云端语音合成，按提交合成的字符计费，由 DeepSeek 账号或 API Key 支付。回复按段提交，停止朗读后不再提交后面的段落。",
            L"Reading aloud uses DeepSeek cloud speech synthesis, billed per submitted character to your DeepSeek account or API key. A reply is submitted one segment at a time, and stopping a reading submits no further segments."));
        renderFieldHint(ctrl->tr(
            L"朗读支持普通话、粤语、英语、日语、韩语、马来语、阿拉伯语、印尼语、泰语和越南语，按回复的文字自动识别语种。",
            L"Reading supports Mandarin, Cantonese, English, Japanese, Korean, Malay, Arabic, Indonesian, Thai, and Vietnamese. The language is detected from the text of the reply."));
        el::ui::Row(
            el::Mod().gapSize(4.f).padding(0.f, 2.f, 0.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
            [ctrl, en](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->openExternalPath(en ? L"https://api-docs.deepseek.com/guides/tts"
                                          : L"https://api-docs.deepseek.com/zh-cn/guides/tts");
                return true;
              }
              return false;
            },
            [&]() {
              renderPluginFormText(ctrl->tr(L"语音合成指南", L"Speech synthesis guide"),
                                   12.f, 400, el::Tk::kColorPrimary);
              renderDshIcon(DshIcon::ExternalLink, 12.f, pal.accent);
            });
      });
    }, onDiscard);
  });
}

}  // namespace dsh::ui
