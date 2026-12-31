#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"
#include "plugin/services/voice_input_service.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {
namespace {

struct VoiceCardDraft {
  std::string sig;
  std::string provider = "deepseek-asr";
  std::string language = "auto";
  int device_index = -1;
  std::wstring asr_endpoint;
  std::wstring asr_model;
  std::wstring api_key_ref;
  std::wstring preview_error;
  std::unordered_set<std::string> reset_keys;
};

struct CachedInputDevices {
  const void* svc_ptr = nullptr;
  std::vector<std::pair<int, std::wstring>> devices;
};

// 从插件声明 Schema 解析识别引擎配置键名（默认 provider）
std::string resolveVoiceProviderKey(const plugin::PluginRuntimeInfo& p) {
  for (const auto& f : p.manifest.config_schema) {
    if (f.key == "provider" || f.key == "asr_provider") return f.key;
  }
  return "provider";
}

bool isValidHttpUrl(std::string_view raw) noexcept {
  return raw.starts_with("http://") || raw.starts_with("https://");
}

// 渲染 8 段彩色 dB 实时电平条（绘制期 30fps 局部刷新，停止试麦后零开销）
void renderEightBarLevelMeter(const std::shared_ptr<plugin::VoiceInputService>& svc,
                              bool previewing,
                              const DshPalette& pal) {
  auto tick = usePaintTick();
  el::ui::PaintBoxProps pb;
  pb.paint = [svc, previewing, tick,
              col_ok = pal.success, col_warn = pal.warning,
              col_hot = pal.danger, col_idle = pal.border_card](el::Canvas& cv, const el::Rect& r) {
    int active_bars = 0;
    if (previewing && svc) {
      const float level = std::clamp(svc->currentInputLevel(), 0.f, 1.f);
      const float db = 20.f * std::log10(std::max(level, 0.00001f));
      const float norm = std::clamp((db + 60.f) / 60.f, 0.f, 1.f);
      active_bars = static_cast<int>(std::ceil(norm * 8.f));
    }
    constexpr int kBars = 8;
    constexpr float kBarW = 4.f;
    constexpr float kGap = 3.f;
    const float total_w = kBars * kBarW + (kBars - 1) * kGap;
    const float x0 = r.x + (r.w - total_w) * 0.5f;
    const float bar_h = std::min(16.f, r.h - 4.f);
    const float y0 = r.y + (r.h - bar_h) * 0.5f;
    for (int i = 0; i < kBars; ++i) {
      el::Color col = col_idle;
      if (i < active_bars) {
        col = (i < 5) ? col_ok : ((i < 7) ? col_warn : col_hot);
      }
      cv.fillRoundRect(el::Rect{x0 + i * (kBarW + kGap), y0, kBarW, bar_h}, 1.5f, col);
    }
    if (previewing && svc) {
      schedulePaintTick(tick, r, 2.f, 1.0 / 30.0);
    }
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(60.f).fixedHeight(24.f));
}

}  // namespace

void renderVoiceInputConfigCard(const std::shared_ptr<AppController>& ctrl,
                                const plugin::PluginRuntimeInfo& p,
                                const DshPalette& pal) {
  el::ui::Key(pluginFormKeyHash("custom_card:voice-input"), [&]() {
    auto draft_st = el::ui::UseState(VoiceCardDraft{});
    auto devices_st = el::ui::UseState(CachedInputDevices{});
    const bool en = ctrl->isEnglish();
    const std::string prov_key = resolveVoiceProviderKey(p);
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    // 离开详情页时自动停止麦克风试麦，释放 WinMM 硬件句柄
    el::ui::UseEffectCleanup(0u, [weak_ctrl = std::weak_ptr<AppController>(ctrl)]() {
      return [weak_ctrl]() {
        if (auto c = weak_ctrl.lock()) {
          if (auto s = c->pluginManager().services().get<plugin::VoiceInputService>();
              s && s->isPreviewingLevel()) {
            s->stopLevelPreview();
          }
        }
      };
    });

    std::string eff_provider = pluginCfgStr(p, prov_key.c_str(), "deepseek-asr");
    if (eff_provider != "custom-http") eff_provider = "deepseek-asr";
    const std::string eff_lang = pluginCfgStr(p, "language", "auto");
    const int eff_dev = static_cast<int>(pluginCfgInt(p, "device_index", -1));
    const std::string eff_endpoint =
        pluginCfgStr(p, "asr_endpoint", "http://127.0.0.1:8000/v1/audio/transcriptions");
    const std::string eff_model = pluginCfgStr(p, "asr_model", "sensevoice-small");
    const std::string eff_key_ref = pluginCfgStr(p, "api_key_ref", "");

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.provider = eff_provider;
      d.language = eff_lang;
      d.device_index = eff_dev;
      d.asr_endpoint = utf::utf8ToWide(eff_endpoint);
      d.asr_model = utf::utf8ToWide(eff_model);
      d.api_key_ref = utf::utf8ToWide(eff_key_ref);
      d.preview_error.clear();
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    auto svc = ctrl->pluginManager().services().get<plugin::VoiceInputService>();
    // 仅在卡片挂载或服务实例切换时枚举一次输入设备，避免每帧同步调用 WinMM 设备查询
    if (devices_st.peek().svc_ptr != svc.get()) {
      auto& cd = devices_st.mutate();
      cd.svc_ptr = svc.get();
      cd.devices = svc ? svc->listInputDevices() : std::vector<std::pair<int, std::wstring>>{};
    }
    const auto cached_devs = devices_st.get();
    const bool previewing = svc && svc->isPreviewingLevel();
    const bool recording = svc && svc->isRecording();

    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st, prov_key](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == prov_key) d.provider = "deepseek-asr";
      else if (key == "language") d.language = "auto";
      else if (key == "device_index") d.device_index = -1;
      else if (key == "asr_endpoint") d.asr_endpoint = L"http://127.0.0.1:8000/v1/audio/transcriptions";
      else if (key == "asr_model") d.asr_model = L"sensevoice-small";
      else if (key == "api_key_ref") d.api_key_ref.clear();
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    // 构建待提交配置补丁与合法性状态
    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    auto stageStr = [&](const std::string& key, const std::string& cur_val, const std::string& eff_val) {
      if (snap.reset_keys.contains(key) && isPluginFieldOverridden(p, key)) {
        dirty = true;
        patch[key] = nullptr;
      } else if (!snap.reset_keys.contains(key) && cur_val != eff_val) {
        dirty = true;
        patch[key] = cur_val;
      }
    };

    stageStr(prov_key, snap.provider, eff_provider);
    stageStr("language", snap.language, eff_lang);
    if (snap.reset_keys.contains("device_index") && isPluginFieldOverridden(p, "device_index")) {
      dirty = true;
      patch["device_index"] = nullptr;
    } else if (!snap.reset_keys.contains("device_index") && snap.device_index != eff_dev) {
      dirty = true;
      patch["device_index"] = snap.device_index;
    }

    const std::string ep_trim = trimAsciiCopy(utf::wideToUtf8(snap.asr_endpoint));
    const std::string model_trim = trimAsciiCopy(utf::wideToUtf8(snap.asr_model));
    const std::string key_ref_trim = trimAsciiCopy(utf::wideToUtf8(snap.api_key_ref));
    const bool endpoint_invalid = (snap.provider == "custom-http") && !isValidHttpUrl(ep_trim);
    if (snap.provider == "custom-http") {
      stageStr("asr_endpoint", ep_trim, eff_endpoint);
      stageStr("asr_model", model_trim, eff_model);
      stageStr("api_key_ref", key_ref_trim, eff_key_ref);
    }

    // 使用缓存的系统麦克风设备列表，默认首项固定为 -1（系统默认）
    std::vector<el::ui::SelectOption> dev_opts;
    bool has_selected_dev = (snap.device_index == -1);
    dev_opts.push_back({std::wstring(ctrl->tr(L"系统默认麦克风 (-1)", L"System default microphone (-1)")), L"-1"});
    if (svc) {
      for (const auto& [idx, name] : cached_devs.devices) {
        if (idx < 0) continue;
        if (idx == snap.device_index) has_selected_dev = true;
        const std::wstring lbl = name.empty()
            ? (std::wstring(ctrl->tr(L"麦克风 ", L"Microphone ")) + std::to_wstring(idx))
            : name;
        dev_opts.push_back({lbl, std::to_wstring(idx)});
      }
    }
    if (!has_selected_dev) {
      dev_opts.push_back({std::wstring(ctrl->tr(L"设备 #", L"Device #")) + std::to_wstring(snap.device_index) +
                              std::wstring(ctrl->tr(L"（当前不可用）", L" (Unavailable)")),
                          std::to_wstring(snap.device_index)});
    }

    const std::vector<el::ui::SelectOption> prov_opts = {
        {std::wstring(ctrl->tr(L"DeepSeek 云端识别（推荐）", L"DeepSeek cloud recognition (recommended)")), L"deepseek-asr"},
        {std::wstring(ctrl->tr(L"自定义本地端点（OpenAI 兼容）", L"Custom local endpoint (OpenAI-compatible)")), L"custom-http"},
    };
    const std::vector<el::ui::SelectOption> lang_opts = {
        {std::wstring(ctrl->tr(L"自动识别", L"Detect automatically")), L"auto"},
        {std::wstring(ctrl->tr(L"中文（普通话）", L"Chinese (Mandarin)")), L"zh"},
        {std::wstring(ctrl->tr(L"英语", L"English")), L"en"},
        {std::wstring(ctrl->tr(L"粤语", L"Cantonese")), L"yue"},
        {std::wstring(ctrl->tr(L"日语", L"Japanese")), L"ja"},
        {std::wstring(ctrl->tr(L"西班牙语", L"Spanish")), L"es"},
        {std::wstring(ctrl->tr(L"法语", L"French")), L"fr"},
        {std::wstring(ctrl->tr(L"德语", L"German")), L"de"},
        {std::wstring(ctrl->tr(L"俄语", L"Russian")), L"ru"},
        {std::wstring(ctrl->tr(L"葡萄牙语", L"Portuguese")), L"pt"},
        {std::wstring(ctrl->tr(L"韩语", L"Korean")), L"ko"},
    };

    // 云端凭据就绪态：服务运行时直接查询实时状态，未启用时回退查宿主账号与 API Key
    plugin::VoiceEngineStatus eng_st;
    if (svc) {
      eng_st = svc->engineStatus();
    } else {
      eng_st.configured_provider = snap.provider;
      eng_st.has_account = ctrl->accountSnapshot().signed_in;
      eng_st.has_api_key = ctrl->hasCredentialRef("DEEPSEEK_API_KEY");
      eng_st.ready = eng_st.has_account || eng_st.has_api_key;
    }

    auto onDiscard = [draft_st, cur_sig, eff_provider, eff_lang, eff_dev, eff_endpoint, eff_model, eff_key_ref]() mutable {
      auto d = draft_st.peek();
      d.sig = cur_sig;
      d.provider = eff_provider;
      d.language = eff_lang;
      d.device_index = eff_dev;
      d.asr_endpoint = utf::utf8ToWide(eff_endpoint);
      d.asr_model = utf::utf8ToWide(eff_model);
      d.api_key_ref = utf::utf8ToWide(eff_key_ref);
      d.reset_keys.clear();
      draft_st.set(std::move(d));
    };

    fx.frame(dirty, !endpoint_invalid,
             [ctrl, patch]() mutable { ctrl->savePluginConfig("voice-input", std::move(patch)); },
             [&]() {
      // 1) 输入设备选择 + 8 段实时电平试麦预览
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
        fx.headRow("device_index", ctrl->tr(L"输入设备", L"Input device"));
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
          el::ui::Key(pluginFormKeyHash("voice:device_select"), [&]() {
            el::ui::SelectProps sp;
            sp.options = &dev_opts;
            sp.value = std::to_wstring(snap.device_index);
            sp.onChange = [draft_st, svc](std::wstring v) mutable {
              int64_t parsed = -1;
              if (!parseStrictInt64(v, parsed)) parsed = -1;
              if (svc && svc->isPreviewingLevel()) svc->stopLevelPreview();
              auto d = draft_st.peek();
              d.device_index = static_cast<int>(parsed);
              d.preview_error.clear();
              d.reset_keys.erase("device_index");
              draft_st.set(std::move(d));
            };
            el::ui::Select(sp, el::Mod().growWeight(1.f));
          });

          el::ui::Key(pluginFormKeyHash("voice:refresh_dev_btn"), [&]() {
            renderSecondaryOutlineBtn(
                pal, ctrl->tr(L"刷新", L"Refresh"), true, !svc,
                [svc, devices_st]() mutable {
                  if (!svc) return;
                  devices_st.set(CachedInputDevices{svc.get(), svc->listInputDevices()});
                });
          });

          renderEightBarLevelMeter(svc, previewing, pal);

          el::ui::Key(pluginFormKeyHash("voice:test_mic_btn"), [&]() {
            renderSecondaryOutlineBtn(
                pal,
                previewing ? ctrl->tr(L"停止测试", L"Stop test") : ctrl->tr(L"测试麦克风", L"Test mic"),
                true, !svc || recording,
                [svc, draft_st, previewing]() mutable {
                  if (!svc) return;
                  if (previewing) {
                    svc->stopLevelPreview();
                    auto d = draft_st.peek();
                    d.preview_error.clear();
                    draft_st.set(std::move(d));
                    return;
                  }
                  if (auto r = svc->startLevelPreview(); !r) {
                    auto d = draft_st.peek();
                    d.preview_error = utf::utf8ToWide(r.error().message);
                    draft_st.set(std::move(d));
                  } else {
                    auto d = draft_st.peek();
                    d.preview_error.clear();
                    draft_st.set(std::move(d));
                  }
                });
          });
        });

        if (!snap.preview_error.empty()) {
          renderFieldHint(snap.preview_error, true);
        } else if (!svc) {
          renderFieldHint(ctrl->tr(L"请先开启语音输入插件，以枚举本机麦克风并进行实时试麦。",
                                   L"Enable Voice input to enumerate system microphones and test input levels."));
        } else if (snap.device_index != eff_dev) {
          renderFieldHint(ctrl->tr(L"已更改输入设备，点击下方「保存」后试麦与录音将使用新设备。",
                                   L"Click Save below to apply the selected microphone to testing and recording."));
        } else {
          renderFieldHint(ctrl->tr(L"试麦仅检测实时音量电平，不会录制或上传音频。",
                                   L"Microphone testing measures live input levels only and does not record or upload audio."));
        }
      });

      fx.divider();

      // 2) 识别引擎选择（DeepSeek 云端 / 自定义 OpenAI 兼容本地端点）
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
        fx.select(prov_key, ctrl->tr(L"识别服务", L"Recognition service"),
                  prov_opts, snap.provider,
                  snap.provider == "deepseek-asr"
                      ? ctrl->tr(L"录音将发送至 DeepSeek 云端语音识别服务，免下载本地模型。",
                                 L"Recordings are transcribed by DeepSeek cloud ASR with no local model download.")
                      : ctrl->tr(L"将录音提交到本机 SenseVoice 或兼容 OpenAI /v1/audio/transcriptions 的自定义端点。",
                                 L"Sends recordings to a local SenseVoice server or OpenAI-compatible /v1/audio/transcriptions endpoint."),
                  bindStagedField(draft_st, &VoiceCardDraft::provider, prov_key));

        if (snap.provider == "deepseek-asr") {
          el::ui::Key(pluginFormKeyHash("voice:cloud_panel"), [&]() {
            fx.subPanel(10.f, [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
                renderPluginStateDot(eng_st.ready ? pal.success : pal.warning, 8.f);
                renderPluginFormText(
                    eng_st.ready
                        ? ctrl->tr(L"云端语音识别已就绪", L"Cloud speech recognition is ready")
                        : ctrl->tr(L"需要登录 DeepSeek 账号或配置 API Key",
                                   L"Requires a DeepSeek account sign-in or API key"),
                    13.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
                if (eng_st.has_account) {
                  renderPluginStatusTag(ctrl->tr(L"已登录账号", L"Account signed in"), PluginTagTone::Success, pal);
                }
                if (eng_st.has_api_key) {
                  renderPluginStatusTag(L"API Key", PluginTagTone::Success, pal);
                }
              });

              if (!eng_st.ready) {
                renderFieldHint(ctrl->tr(
                    L"登录 DeepSeek 账号，或在「模型」设置中配置 API Key 后即可直接使用云端语音识别。",
                    L"Sign in to DeepSeek or configure an API key in Models settings to start using cloud recognition."));
                el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  renderPrimaryActionBtn(pal, ctrl->tr(L"登录 DeepSeek", L"Sign in to DeepSeek"), false,
                                         [ctrl]() { ctrl->openAccountSignInModal(true); });
                  renderSecondaryOutlineBtn(pal, ctrl->tr(L"前往模型设置", L"Open Models settings"), true, false,
                                            [ctrl]() { ctrl->openSettings(SettingsSection::Models); });
                });
              }

              renderFieldHint(ctrl->tr(
                  L"使用云端识别会产生费用，由 DeepSeek 账号或 API Key 支付。",
                  L"Cloud recognition is billed to your DeepSeek account or API key."));

              el::ui::Row(
                  el::Mod().gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  [ctrl, en](el::Event& ev) {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      ctrl->openExternalPath(en ? L"https://api-docs.deepseek.com/guides/asr"
                                                : L"https://api-docs.deepseek.com/zh-cn/guides/asr");
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    renderPluginFormText(ctrl->tr(L"语音识别指南", L"Speech recognition guide"),
                                         12.f, 400, el::Tk::kColorPrimary);
                    renderDshIcon(DshIcon::ExternalLink, 12.f, pal.accent);
                  });
            });
          });
        } else {
          el::ui::Key(pluginFormKeyHash("voice:custom_panel"), [&]() {
            fx.subPanel(12.f, [&]() {
              fx.input("asr_endpoint", ctrl->tr(L"语音转写 API 地址", L"ASR Endpoint URL"),
                       snap.asr_endpoint, L"http://127.0.0.1:8000/v1/audio/transcriptions", endpoint_invalid,
                       endpoint_invalid
                           ? ctrl->tr(L"请输入以 http:// 或 https:// 开头的完整接口地址。",
                                      L"Enter a valid endpoint URL starting with http:// or https://.")
                           : ctrl->tr(L"兼容 OpenAI /v1/audio/transcriptions 的本机 SenseVoice 或远端转写地址。",
                                      L"Local SenseVoice or OpenAI-compatible /v1/audio/transcriptions URL."),
                       bindStagedField(draft_st, &VoiceCardDraft::asr_endpoint, "asr_endpoint"));

              fx.input("asr_model", ctrl->tr(L"转写模型名称", L"ASR Model Name"),
                       snap.asr_model, L"sensevoice-small", false,
                       ctrl->tr(L"例如 sensevoice-small 或 whisper-1。",
                                L"For example sensevoice-small or whisper-1."),
                       bindStagedField(draft_st, &VoiceCardDraft::asr_model, "asr_model"));

              fx.input("api_key_ref", ctrl->tr(L"可选凭据引用名", L"Credential Reference"),
                       snap.api_key_ref, ctrl->tr(L"留空表示无需鉴权", L"Leave blank if no auth needed"), false,
                       ctrl->tr(L"使用需鉴权端点时填入凭据管理器中的密钥引用名。",
                                L"Optional credential store reference name for authenticated endpoints."),
                       bindStagedField(draft_st, &VoiceCardDraft::api_key_ref, "api_key_ref"));
            });
          });
        }
      });

      fx.divider();

      // 3) 识别语言下拉（auto + 11 语种）
      fx.select("language", ctrl->tr(L"识别语言", L"Recognition language"),
                lang_opts, snap.language,
                snap.provider == "deepseek-asr"
                    ? ctrl->tr(L"选择自动识别或指定语种提示；云端识别可自动判断说话语种。",
                               L"Detect automatically or provide a spoken language hint; cloud ASR detects languages automatically.")
                    : ctrl->tr(L"选择自动语种检测或指定目标说话语种提示。",
                               L"Automatic detection or explicit spoken language hint."),
                bindStagedField(draft_st, &VoiceCardDraft::language, "language"));
    }, onDiscard);
  });
}

}  // namespace dsh::ui
