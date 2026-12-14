#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/views/settings/chat_import_modal.h"

#include "base/utf.h"
#include "el/gfx/svg_doc.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/inspect/timeline_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <unordered_set>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

constexpr std::wstring_view trW(bool en, std::wstring_view zh, std::wstring_view en_s) noexcept {
  return en ? en_s : zh;
}

void emitTxt(std::wstring_view text, el::TokenId font = el::Tk::kFontBase, el::TokenId col = el::Tk::kColorTextPrimary,
             float sz = 0.f, int weight = 400, bool selectable = false, int max_lines = 0, el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  if (sz > 0.f) { fs.size = sz; fs.weight = weight; fs.lineHeight = 0.f; }
  el::ui::TextProps tp{text, font, col};
  if (sz > 0.f) tp.fontSpec = &fs;
  tp.selectable = selectable;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitBtn(std::wstring_view label, std::function<void()> onClick,
             el::ui::ButtonType type = el::ui::ButtonType::Default, bool disabled = false) {
  el::ui::ButtonProps b;
  b.label = label; b.size = el::ControlSize::Sm; b.type = type; b.disabled = disabled; b.onClick = std::move(onClick);
  el::ui::Button(b);
}

template <typename Fn>
auto onTap(Fn&& fn) {
  return [f = std::forward<Fn>(fn)](el::Event& ev) mutable -> bool {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    f();
    return true;
  };
}

void paintInlineSvg(const char* key, std::string_view xml, float size, el::Color color) {
  el::ui::PaintBoxProps pb;
  pb.paint = [key, xml, color](el::Canvas& cv, const el::Rect& r) {
    static std::unordered_map<std::string, el::SvgDocument> docs;
    auto it = docs.find(key);
    if (it == docs.end()) {
      el::SvgDocument doc;
      el::SvgDocument::parse(xml, &doc);
      it = docs.emplace(key, std::move(doc)).first;
    }
    it->second.paint(cv, r, color, true);
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

}  // namespace

bool UiPluginHost::renderToolMetaCard(const ChatDisplayItem& item, const DshPalette& pal) {
  if (!item.hasToolMeta()) return false;
  if (item.tool_card_type.empty() &&
      item.tool_meta_json.find("\"cardType\"") == std::string::npos &&
      item.tool_meta_json.find("\"timeline\"") == std::string::npos) {
    return false;
  }
  const nlohmann::json m = item.parseToolMeta();
  if (!m.is_object() || m.empty()) return false;
  const bool en = bridge_.isEnglish();
  const std::string ctype = item.tool_card_type.empty() ? m.value("cardType", std::string{}) : item.tool_card_type;
  if (ctype.empty() && !(m.contains("timeline") && m["timeline"].is_object())) return false;

  auto emitMetaCard = [&](std::wstring_view headline, std::wstring_view detail, el::TokenId det_font = el::Tk::kFontBase) {
    el::ui::Column(el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(10.f).padding(12.f, 8.f).gapSize(4.f), [&]() {
      emitTxt(headline, el::Tk::kFontMono, el::Tk::kColorPrimary);
      if (!detail.empty()) emitTxt(detail, det_font, el::Tk::kColorTextSecondary, 0.f, 400, true);
    });
  };

  if (ctype == "subagent") {
    const std::wstring cid = utf::utf8ToWide(m.value("childSessionId", std::string{}));
    const std::wstring hdr = std::wstring(trW(en, L"子智能体 [", L"Subagent [")) + utf::utf8ToWide(m.value("role", std::string{"Subagent"})) + L"]" +
                             std::wstring(m.value("forked", false) ? trW(en, L" · 继承前缀缓存", L" · Forked prefix") : trW(en, L" · 独立会话", L" · Fresh session")) +
                             (cid.empty() ? L"" : (L" (" + cid + L")"));
    const std::wstring out_w = utf::utf8ToWide(utf::capUtf8Prefix(item.tool_output_utf8, 4500));
    emitMetaCard(hdr, std::wstring_view(out_w).substr(0, std::min<size_t>(out_w.size(), 1500)));
    return true;
  }
  const nlohmann::json* ws_arr = nullptr;
  if (ctype == "web_search") {
    if (m.contains("sources") && m["sources"].is_array() && !m["sources"].empty()) ws_arr = &m["sources"];
    else if (m.contains("results") && m["results"].is_array() && !m["results"].empty()) ws_arr = &m["results"];
  }
  if (ws_arr != nullptr) {
    el::ui::Column(el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(10.f).padding(12.f, 8.f).gapSize(4.f), [&]() {
      size_t ridx = 0;
      for (const auto& r : *ws_arr) {
        if (!r.is_object()) continue;
        const std::string title = (r.contains("title") && r["title"].is_string()) ? r["title"].get<std::string>() : std::string{};
        const std::string url = (r.contains("url") && r["url"].is_string()) ? r["url"].get<std::string>() : std::string{};
        el::ui::Key(ridx++, [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(1.f), [&]() {
            emitTxt(utf::utf8ToWide(title.empty() ? url : title), el::Tk::kFontBase, el::Tk::kColorPrimary, 12.5f, 600);
            emitTxt(utf::utf8ToWide(url), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.f, 400, false, 1);
          });
        });
      }
    });
    return true;
  }
  if (ctype == "worktree") {
    el::ui::Row(el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(10.f).padding(12.f, 8.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
      emitTxt(L"⎇ " + utf::utf8ToWide(m.value("branch", std::string{})), el::Tk::kFontMono, el::Tk::kColorPrimary);
      emitTxt(utf::utf8ToWide(m.value("path", std::string{})), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 0.f, 400, false, 1, el::Mod().growWeight(1.f));
    });
    return true;
  }
  if (ctype == "timeline" || ctype == "timeline_report" ||
      (m.contains("timeline") && m["timeline"].is_object())) {
    auto svc = mgr_ ? mgr_->services().get<plugin::TimelineService>() : nullptr;
    return renderTimelineTaskCard(bridge_, svc, item, pal, &m);
  }
  if (ctype == "ralph") {
    const std::wstring st = utf::utf8ToWide(m.value("status", std::string{"complete"}));
    const std::wstring sum = utf::utf8ToWide(m.value("summary", std::string{}));
    const int rounds = m.value("roundsStarted", 1);
    emitMetaCard(en ? (L"Ralph Loop [" + st + L" · " + std::to_wstring(rounds) + L" rounds]")
                    : (L"Ralph 循环 [" + st + L" · " + std::to_wstring(rounds) + L" 轮]"),
                 std::wstring_view(sum).substr(0, std::min<size_t>(sum.size(), 1200)));
    return true;
  }
  if (ctype == "browser_screenshot") {
    const int w = m.value("width", 0), h = m.value("height", 0);
    std::wstring hdr(trW(en, L"内置浏览器截屏", L"Browser Screenshot"));
    if (w > 0 && h > 0) hdr += L" · " + std::to_wstring(w) + L"×" + std::to_wstring(h);
    if (m.value("fullPage", false)) hdr += std::wstring(trW(en, L" · 整页", L" · Full page"));
    emitMetaCard(hdr, utf::utf8ToWide(m.value("url", std::string{})), el::Tk::kFontMono);
    return true;
  }
  // 外部插件自定义工具卡片（结构化原生声明卡 plugin_card 或嵌入式 WebView 卡 plugin_webview）
  if (ctype == "plugin_card") {
    const std::string pid = m.value("pluginId", std::string{});
    const std::wstring title = utf::utf8ToWide(m.value("title", std::string{"Plugin Result"}));
    const std::wstring subtitle = utf::utf8ToWide(m.value("subtitle", std::string{}));
    const std::wstring summary = utf::utf8ToWide(m.value("summary", std::string{}));
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_surface)
            .border(pal.border_card, 1.f)
            .radius(10.f)
            .padding(12.f, 9.f)
            .gapSize(6.f),
        [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            if (const std::string ic = m.value("icon", std::string{}); !ic.empty()) {
              renderPluginSemanticIcon(ic, 14.f, pal.accent);
            }
            emitTxt(title, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 600, false, 1,
                    el::Mod().growWeight(1.f));
            if (const std::string badge = m.value("badge", std::string{}); !badge.empty()) {
              el::ui::Box(el::Mod().padding(6.f, 1.f).background(pal.accent_soft).radius(6.f), [&]() {
                emitTxt(utf::utf8ToWide(badge), el::Tk::kFontBase, el::Tk::kColorPrimary, 11.f, 600);
              });
            }
          });
          if (!subtitle.empty()) emitTxt(subtitle, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.f, 400);
          if (!summary.empty()) emitTxt(summary, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 12.5f, 400, true);
          if (m.contains("fields") && m["fields"].is_array()) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(3.f), [&]() {
              size_t fi = 0;
              for (const auto& f : m["fields"]) {
                if (!f.is_object() || fi >= 16) break;
                el::ui::Key(fi++, [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    emitTxt(utf::utf8ToWide(f.value("label", std::string{})), el::Tk::kFontBase,
                            el::Tk::kColorTextPlaceholder, 12.f, 500, false, 1, el::Mod().fixedWidth(112.f));
                    emitTxt(utf::utf8ToWide(f.value("value", std::string{})), el::Tk::kFontMono,
                            el::Tk::kColorTextPrimary, 12.f, 400, true, 0, el::Mod().growWeight(1.f));
                  });
                });
              }
            });
          }
          if (!pid.empty() && m.contains("actions") && m["actions"].is_array() && !m["actions"].empty()) {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).justifyContent(el::Justify::End), [&]() {
              for (const auto& act : m["actions"]) {
                if (!act.is_object()) continue;
                const std::string aid = act.value("actionId", act.value("id", std::string{}));
                const std::string lbl = act.value("label", aid);
                const nlohmann::json pl = act.contains("payload") ? act["payload"] : nlohmann::json::object();
                if (aid.empty()) continue;
                emitBtn(utf::utf8ToWide(lbl), [this, pid, aid, pl, call_id = item.call_id]() {
                  nlohmann::json body = pl.is_object() ? pl : nlohmann::json::object();
                  body["callId"] = call_id;
                  dispatchSlotAction(pid, "chat.tool_cards", aid, body);
                });
              }
            });
          }
        });
    return true;
  }
  if (ctype == "plugin_webview" && ui_gateway_) {
    const std::string pid = m.value("pluginId", std::string{});
    const std::string entry = m.value("entry", std::string{"index.html"});
    const float h = static_cast<float>(std::clamp(m.value("height", 260), 120, 640));
    if (!pid.empty() && ui_gateway_->ensureStarted()) {
      ui_gateway_->updateUiContext(pal, bridge_.isDarkTheme(), en);
      std::string url = ui_gateway_->pageUrl(pid, entry);
      if (!item.call_id.empty()) {
        url += (url.find('?') == std::string::npos ? "?callId=" : "&callId=") + item.call_id;
      }
      el::ui::Key(fnv1a64("ptc_wv:" + pid + ":" + item.call_id), [&]() {
        auto wv_ctrl = el::ui::UseMemo<std::shared_ptr<el::ui::WebViewController>>(
            1u, []() { return el::ui::WebViewController::create(); });
        const std::wstring url_w = utf::utf8ToWide(url);
        el::ui::NativeWebViewProps wp;
        wp.url = url_w;
        wp.controller = wv_ctrl;
        // DirectComposition 合成模式支持浮层/弹窗直接叠绘在活网页上方；仅回退 HWND 模式时主动避让模态弹窗
        wp.visible = (wv_ctrl && wv_ctrl->isCompositionMode()) || !bridge_.isModalObscuringWebView();
        wp.showToolbar = false;
        wp.airspaceAutoHide = true;
        wp.cornerRadius = 10.f;
        wp.scrollToContainer = true;
        wp.onNewWindowRequested = [this](const std::wstring& u) { bridge_.openLink(u); };
        el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(h).radius(10.f).border(pal.border_card, 1.f));
      });
      return true;
    }
  }
  return false;
}

// 原位接管展开思考块：单一份 Markdown 正文支持流式节流自动翻译与「查看原文 / 查看译文」无缝切换
bool UiPluginHost::renderReasoningBody(const ChatDisplayItem& item, const DshPalette& pal, float body_fs) {
  if (!mgr_ || !mgr_->isActive("cot-translation") || item.body.empty()) return false;
  auto svc = mgr_->services().get<plugin::CotTranslationService>();
  if (!svc) return false;

  const std::string& sid = bridge_.activeSessionId();
  const uint64_t gen = bridge_.chatViewGeneration();
  const bool hydrated_ready = ensureCotHydratedAsync(sid, gen);
  const uint64_t scoped_id = fnv1a64(sid) ^ (item.stable_id * 0x9E3779B97F4A7C15ULL);

  el::ui::Key(scoped_id ^ fnv1a64("cot_reasoning_body"), [&]() {
    auto show_original = el::ui::UseState(false);
    auto last_triggered_bytes = el::ui::UseState<size_t>(0);
    auto last_triggered_done = el::ui::UseState(false);

    const bool en = bridge_.isEnglish();
    const bool busy = svc->isTranslating(scoped_id);
    const std::string raw_u8 = utf::wideToUtf8(item.body);
    const size_t cur_bytes = raw_u8.size();
    if (cur_bytes < last_triggered_bytes.peek()) {
      last_triggered_bytes.set(0);
      last_triggered_done.set(false);
    }

    const auto exact = svc->findCachedForText(sid, scoped_id, raw_u8, en);
    const auto cached = exact.has_value() ? exact : svc->findCached(scoped_id);
    const auto err = svc->lastError(scoped_id);

    if (hydrated_ready && !show_original.peek() && !exact.has_value() && !busy && !err.has_value()) {
      const bool should_trigger_stream = !item.tool_done && cur_bytes >= 120 &&
                                         (last_triggered_bytes.peek() == 0 || cur_bytes >= last_triggered_bytes.peek() + 120);
      const bool should_trigger_final = item.tool_done &&
                                        (!last_triggered_done.peek() || cur_bytes != last_triggered_bytes.peek());
      if (should_trigger_stream || should_trigger_final) {
        last_triggered_bytes.set(cur_bytes);
        last_triggered_done.set(item.tool_done);
        svc->translateForSessionAsync(sid, scoped_id, raw_u8, en);
      }
    }

    el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
      el::ui::Key(fnv1a64("cot:hdr"), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().minSize(0.f, 20.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
          if (cached.has_value() && !err.has_value()) {
            el::ui::Key(fnv1a64("cot:toggle"), [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  pal.bg_subtle, pal.bg_hover, 5.f, pal.border_hairline, 1.f,
                  [show_original](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      show_original.set(!show_original.peek());
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    emitTxt(show_original.get() ? trW(en, L"查看译文", L"Show translation")
                                                : trW(en, L"查看原文", L"Show original"),
                            el::Tk::kFontBase, el::Tk::kColorPrimary, 11.5f, 500);
                  });
            });
          }
          if (busy) {
            el::ui::Key(fnv1a64("cot:busy"), [&]() {
              el::ui::TextShimmerProps sh;
              sh.text = trW(en, L"翻译中…", L"Translating…");
              sh.active = true;
              el::ui::TextShimmer(sh);
            });
          } else if (err.has_value()) {
            el::ui::Key(fnv1a64("cot:err"), [&]() {
              el::ui::Row(el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
                emitTxt(std::wstring(trW(en, L"翻译失败：", L"Translation failed: ")) + utf::utf8ToWide(*err),
                        el::Tk::kFontBase, el::Tk::kColorDanger, 11.5f, 400, false, 1, el::Mod().growWeight(1.f));
                emitBtn(trW(en, L"重试", L"Retry"),
                        [svc, sid, id = scoped_id, raw_u8, en, last_triggered_bytes, last_triggered_done, cur_bytes, done = item.tool_done]() mutable {
                          last_triggered_bytes.set(cur_bytes);
                          last_triggered_done.set(done);
                          svc->retry(sid, id, raw_u8, en);
                        },
                        el::ui::ButtonType::Text);
              });
            });
          }
        });
      });

      el::ui::Key(fnv1a64("cot:md"), [&]() {
        const bool showing_trans = cached.has_value() && !err.has_value() && !show_original.get();
        const std::wstring md_w = showing_trans ? utf::utf8ToWide(*cached) : item.body;
        // 对齐原版 --dsh-content-font-size-secondary 与 MarkdownText .compact 规格
        const float secondary_fs = std::min(body_fs - 1.f, std::max(13.f, body_fs - 2.f));
        const float compact_lh = 20.f + (secondary_fs - 13.f);
        el::ui::MarkdownProps mp;
        mp.markdown = md_w;
        mp.fontSize = secondary_fs;
        mp.lineHeightScale = compact_lh / std::max(9.f, secondary_fs);
        mp.blockGap = 4.f;
        mp.compact = true;
        mp.codeThemeLight = L"dsh-compact-light";
        mp.codeThemeDark = L"dsh-compact-dark";
        mp.selectable = true;
        mp.enableGfm = true;
        mp.enableLatex = true;
        mp.locale = en ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
        mp.onLinkClick = [alive = std::weak_ptr<AliveGuard>(alive_guard_)](std::wstring_view url) {
          if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) {
            g->bridge->openLink(url);
          }
        };
        el::ui::Markdown(mp, el::Mod().fillMaxWidth());
      });
    });
  });
  return true;
}

void UiPluginHost::renderReasoningTranslationSlot(const ChatDisplayItem& item, const DshPalette& pal, float body_fs) {
  (void)renderReasoningBody(item, pal, body_fs);
}

// Welcome Hero 顶栏「工作树」新会话隔离开关胶囊（仅本地非远程工作区且启用 Forge 时展示）
void UiPluginHost::renderHeroWorktreeSlot(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  if (!mgr_ || !mgr_->isActive("forge") || !ctrl) return;
  if (ctrl->activeWorkspacePath().empty() || ctrl->isActiveWorkspaceRemote() ||
      ctrl->activeWorkspaceUtf8().starts_with("ssh://")) {
    return;
  }

  el::ui::Key(fnv1a64("hero:worktree_toggle"), [&]() {
    const bool active = ctrl->isHeroWorktreeEnabled();
    const bool busy = ctrl->isHeroWorktreeBusy();
    const bool en = ctrl->isEnglish();
    const std::string& branch = ctrl->heroWorktreeBranch();
    const std::wstring label = busy
        ? std::wstring(trW(en, L"创建中…", L"Creating…"))
        : (active && !branch.empty() ? utf::utf8ToWide(branch) : std::wstring(trW(en, L"工作树", L"Worktree")));
    const std::wstring tip = active
        ? std::wstring(trW(en, L"已进入隔离工作树，点击返回主仓库", L"Isolated worktree active · click to return to main repo"))
        : std::wstring(trW(en, L"在独立 Git 工作树中开启新会话", L"Start new session in an isolated Git worktree"));

    renderDshTooltip(tip, el::Placement::BelowCenter, [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod()
              .fixedHeight(28.f)
              .padding(8.f, 0.f)
              .gapSize(5.f)
              .alignItems(el::Align::Center)
              .cursorShape(busy ? el::CursorShape::Arrow : el::CursorShape::Hand),
          active ? pal.bg_preview_badge : el::Color(0u),
          active ? pal.bg_preview_badge.mix(pal.accent, 0.10f) : pal.bg_hover,
          8.f, el::Color(0u), 0.f,
          [ctrl, busy](el::Event& ev) {
            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
              if (!busy) ctrl->toggleHeroWorktree();
              ev.stop();
              return true;
            }
            return false;
          },
          [&]() {
            renderDshIcon(DshIcon::GitFork, 14.5f, active ? pal.accent : pal.text_secondary);
            emitTxt(label, active && !branch.empty() ? el::Tk::kFontMono : el::Tk::kFontBase,
                    active ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary,
                    active && !branch.empty() ? 12.f : 13.f, 500, false, 1, el::Mod().maxSize(180.f, 20.f));
          });
    }, {}, 400);
  });
}

void UiPluginHost::renderComposerTopDockSlot(const DshPalette& pal) {
  if (!mgr_ || !mgr_->isActive("timeline")) return;
  auto svc = mgr_->services().get<plugin::TimelineService>();
  const std::string& sid = bridge_.activeSessionId();
  if (!svc || sid.empty()) return;
  const auto snap = svc->snapshot();
  auto it = snap->by_session.find(sid);
  if (it == snap->by_session.end() || it->second.trees.empty()) return;

  renderTimelineTaskDock(bridge_, svc, pal);
}

void UiPluginHost::renderComposerLeftSlot(const DshPalette& pal) {
  if (!mgr_) return;
  const bool en = bridge_.isEnglish();

  // 1) 内置工作树分支胶囊
  if (mgr_->isActive("forge") || mgr_->isActive("worktree")) {
    if (auto svc = mgr_->services().get<plugin::WorktreeService>()) {
      const auto snap = svc->snapshot();
      if (auto it = snap->by_session.find(bridge_.activeSessionId()); it != snap->by_session.end()) {
        const bool use_forge = mgr_->isActive("forge");
        el::ui::Key(fnv1a64("plugin_composer_left"), [&]() {
          el::ui::Box(
              el::Mod().fixedHeight(28.f).background(pal.bg_preview_badge).radius(8.f).padding(8.f, 0.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
              onTap([alive = std::weak_ptr<AliveGuard>(alive_guard_), use_forge, en]() {
                if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) {
                  g->bridge->openDockTab(
                      use_forge ? L"forge" : L"worktree",
                      use_forge ? trW(en, L"变更请求与工作树", L"Forge & Worktree")
                                : trW(en, L"工作树与 PR", L"Worktrees & PR"));
                }
              }),
              [&]() { emitTxt(L"⎇ " + utf::utf8ToWide(it->second.branch), el::Tk::kFontMono, el::Tk::kColorPrimary, 12.f, 500); });
        });
      }
    }
  }

  // 2) 外部插件声明式 + 动态 composer.actions 扩展按钮槽位
  auto renderComposerActionPill = [&](const std::string& pid, const std::string& id,
                                      const std::wstring& lbl, const std::string& icon,
                                      const std::string& badge, const std::string& action_id,
                                      const std::string& prompt_tpl, const std::string& dock_kind,
                                      bool active, bool disabled) {
    el::ui::Key(fnv1a64("ext_comp_act:" + pid + ":" + id), [&]() {
      el::ui::Row(
          el::Mod()
              .fixedHeight(28.f)
              .background(active ? pal.accent_soft : pal.bg_subtle)
              .border(active ? pal.accent : pal.border_hairline, active ? 1.f : 0.5f)
              .radius(8.f)
              .padding(8.f, 0.f)
              .gapSize(5.f)
              .alignItems(el::Align::Center)
              .justifyContent(el::Justify::Center)
              .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
              .opacity(disabled ? 0.5f : 1.f),
          onTap([this, alive = std::weak_ptr<AliveGuard>(alive_guard_), pid, id, action_id, prompt_tpl,
                 dock_kind, lbl, disabled]() {
            if (disabled) return;
            if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) {
              if (!action_id.empty()) {
                dispatchSlotAction(pid, "composer.actions", action_id,
                                   {{"id", id},
                                    {"sessionId", g->bridge->activeSessionId()},
                                    {"workspace", g->bridge->activeWorkspaceUtf8()}});
              }
              if (!dock_kind.empty()) g->bridge->openDockTab(utf::utf8ToWide(dock_kind), lbl);
              if (!prompt_tpl.empty()) g->bridge->appendComposerDraft(utf::utf8ToWide(prompt_tpl));
            }
          }),
          [&]() {
            if (!icon.empty()) renderPluginSemanticIcon(icon, 13.f, active ? pal.accent : pal.text_secondary);
            emitTxt(lbl, el::Tk::kFontBase, active ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary, 12.f, 500);
            if (!badge.empty()) {
              emitTxt(utf::utf8ToWide(badge), el::Tk::kFontBase, el::Tk::kColorPrimary, 10.5f, 600);
            }
          });
    });
  };

  // 动态槽位项优先覆盖同名静态清单项，避免重复渲染相同按钮
  std::unordered_set<std::string> dyn_comp_ids;
  if (auto cstore = mgr_->services().get<plugin::UiContributionStore>()) {
    for (const auto& act : cstore->listDynamicActions("composer")) {
      dyn_comp_ids.insert(act.plugin_id + ":" + act.id);
      renderComposerActionPill(act.plugin_id, act.id, utf::utf8ToWide(en ? act.label_en : act.label_zh),
                               act.icon, act.badge, act.action_id, act.prompt_template, act.dock_tab_kind,
                               act.active, act.disabled);
    }
  }
  if (auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>()) {
    for (const auto& entry : reg->list()) {
      for (const auto& act : entry.composer_actions) {
        if (dyn_comp_ids.contains(entry.plugin_id + ":" + act.id)) continue;
        renderComposerActionPill(entry.plugin_id, act.id, utf::utf8ToWide(en ? act.label_en : act.label_zh),
                                 act.icon, {}, act.action_id, act.prompt_template, act.dock_tab_kind, false, false);
      }
    }
  }
}

void UiPluginHost::renderMessageActionsSlot(std::wstring_view message_text, const DshPalette& pal) {
  if (!mgr_) return;
  const bool en = bridge_.isEnglish();
  const std::wstring msg_copy(message_text);
  auto renderMsgActionPill = [&](const std::string& pid, const std::string& id,
                                 const std::wstring& lbl, const std::string& icon,
                                 const std::string& action_id, const std::string& prompt_tpl,
                                 const std::string& dock_kind, bool disabled) {
    el::ui::Key(fnv1a64("ext_msg_act:" + pid + ":" + id), [&]() {
      el::ui::Row(
          el::Mod()
              .fixedHeight(24.f)
              .background(pal.bg_subtle)
              .border(pal.border_hairline, 0.5f)
              .radius(6.f)
              .padding(7.f, 0.f)
              .gapSize(4.f)
              .alignItems(el::Align::Center)
              .justifyContent(el::Justify::Center)
              .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
              .opacity(disabled ? 0.5f : 1.f),
          onTap([this, alive = std::weak_ptr<AliveGuard>(alive_guard_), pid, id, action_id, prompt_tpl,
                 dock_kind, lbl, msg_copy, disabled]() {
            if (disabled) return;
            if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) {
              if (!action_id.empty()) {
                dispatchSlotAction(pid, "message.actions", action_id,
                                   {{"id", id},
                                    {"sessionId", g->bridge->activeSessionId()},
                                    {"messageText", utf::wideToUtf8(msg_copy)}});
              }
              if (!dock_kind.empty()) g->bridge->openDockTab(utf::utf8ToWide(dock_kind), lbl);
              if (!prompt_tpl.empty()) {
                std::wstring expanded = utf::utf8ToWide(prompt_tpl);
                constexpr std::wstring_view kPh = L"{{message}}";
                size_t pos = 0;
                while ((pos = expanded.find(kPh, pos)) != std::wstring::npos) {
                  expanded.replace(pos, kPh.size(), msg_copy);
                  pos += msg_copy.size();
                }
                g->bridge->appendComposerDraft(expanded);
              }
            }
          }),
          [&]() {
            if (!icon.empty()) renderPluginSemanticIcon(icon, 12.f, pal.text_secondary);
            emitTxt(lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f, 500);
          });
    });
  };

  std::unordered_set<std::string> dyn_msg_ids;
  if (auto cstore = mgr_->services().get<plugin::UiContributionStore>()) {
    for (const auto& act : cstore->listDynamicActions("message")) {
      dyn_msg_ids.insert(act.plugin_id + ":" + act.id);
      renderMsgActionPill(act.plugin_id, act.id, utf::utf8ToWide(en ? act.label_en : act.label_zh),
                          act.icon, act.action_id, act.prompt_template, act.dock_tab_kind, act.disabled);
    }
  }
  if (auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>()) {
    for (const auto& entry : reg->list()) {
      for (const auto& act : entry.message_actions) {
        if (dyn_msg_ids.contains(entry.plugin_id + ":" + act.id)) continue;
        renderMsgActionPill(entry.plugin_id, act.id, utf::utf8ToWide(en ? act.label_en : act.label_zh),
                            act.icon, act.action_id, act.prompt_template, act.dock_tab_kind, false);
      }
    }
  }
}

void UiPluginHost::renderComposerRightSlot(const DshPalette& pal) {
  if (!mgr_ || !mgr_->isActive("voice-input")) return;
  auto svc = mgr_->services().get<plugin::VoiceInputService>();
  if (!svc) return;

  el::ui::Key(fnv1a64("plugin_composer_right"), [&]() {
    const bool rec = svc->isRecording(), trans = svc->isTranscribing(), en = bridge_.isEnglish();
    auto guard = alive_guard_;
    auto wave_tick = el::ui::UseState<int>(0);
    auto wave_armed = el::ui::UseState(false);

    if (rec) {
      el::ui::Key(fnv1a64("plugin_composer_right:rec"), [&]() {
        (void)wave_tick.get();
        if (!wave_armed.peek()) {
          wave_armed.set(true);
          std::weak_ptr<AliveGuard> weak_guard = alive_guard_;
          std::weak_ptr<plugin::PluginManager> weak_mgr = mgr_;
          el::postDelayed(0.08, [weak_guard, weak_mgr, wave_armed, wave_tick]() mutable {
            auto g = weak_guard.lock();
            auto m = weak_mgr.lock();
            if (!g || !g->alive.load(std::memory_order_acquire) || !m || !m->isActive("voice-input") ||
                !wave_armed.valid() || !wave_tick.valid()) {
              return;
            }
            wave_armed.set(false);
            wave_tick.set(wave_tick.peek() + 1);
          });
        }
        const int phase = wave_tick.peek();
        const float lvl = std::clamp(svc->currentInputLevel(), 0.f, 1.f);
        el::ui::Row(el::Mod().fixedHeight(28.f).background(pal.accent_soft).border(pal.accent, 1.f).radius(999.f).padding(10.f, 0.f, 6.f, 0.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
          el::ui::PaintBoxProps bars;
          bars.paint = [phase, lvl, bar_col = pal.accent](el::Canvas& cv, const el::Rect& r) {
            for (int i = 0; i < 5; ++i) {
              const float osc = 0.25f + (0.35f + 0.40f * lvl) * std::abs(std::sin((phase * 0.55f) + i * 0.85f));
              const float bh = std::max(3.f, (r.h - 3.f) * std::clamp(osc + lvl * 0.35f, 0.2f, 1.f));
              cv.fillRoundRect(el::Rect{r.x + i * 4.5f, r.y + (r.h - bh) * 0.5f, 2.5f, bh}, 1.2f, bar_col);
            }
          };
          el::ui::PaintBox(bars, el::Mod().fixedWidth(22.f).fixedHeight(16.f));
          el::ui::Box(el::Mod().fixedWidth(20.f).fixedHeight(20.f).radius(999.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                      onTap([svc]() { svc->cancelRecording(); }), [&]() { renderDshIcon(DshIcon::WinClose, 11.f, pal.text_secondary); });
          el::ui::Box(el::Mod().fixedWidth(20.f).fixedHeight(20.f).radius(999.f).background(pal.accent).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                      onTap([guard, svc]() {
                        svc->stopAndTranscribeAsync([guard](Result<std::string> res) {
                          std::scoped_lock lk(guard->mu);
                          if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
                          guard->bridge->postUi([guard, r = std::move(res)]() {
                            std::scoped_lock ulk(guard->mu);
                            if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
                            if (!r) guard->bridge->showBanner(utf::utf8ToWide(r.error().message));
                            else if (!r.value().empty()) guard->bridge->appendComposerDraft(utf::utf8ToWide(r.value()));
                          });
                        });
                      }),
                      [&]() { renderDshIcon(DshIcon::StopSquare, 11.f, el::Color(0xFFFFFFFFu)); });
        });
      });
      return;
    }

    el::ui::Key(fnv1a64("plugin_composer_right:idle"), [&]() {
      static constexpr std::string_view kMicSvg =
          R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3Z"/><path d="M19 10v2a7 7 0 0 1-14 0v-2"/><line x1="12" x2="12" y1="19" y2="22"/></svg>)";
      renderDshTooltip(trW(en, L"语音输入", L"Voice input"), el::Placement::AboveCenter, [&]() {
        el::ui::Row(
            el::Mod().fixedHeight(28.f).minSize(28.f, 28.f).background(pal.bg_hover).radius(999.f).padding(trans ? 10.f : 6.f, 0.f).gapSize(4.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(trans ? el::CursorShape::Arrow : el::CursorShape::Hand),
            [guard, svc, trans](el::Event& ev) {
              if (ev.type != el::EventType::PointerDown || ev.button != 0 || trans) return false;
              if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
                if (auto r = svc->startRecording(); !r) guard->bridge->showBanner(utf::utf8ToWide(r.error().message));
              }
              return true;
            },
            [&]() {
              paintInlineSvg("plugin_voice_mic", kMicSvg, 15.f, trans ? pal.accent : pal.text_secondary);
              if (trans) emitTxt(trW(en, L"转写中…", L"Transcribing…"), el::Tk::kFontBase, el::Tk::kColorPrimary, 11.5f);
            });
      });
    });
  });
}

void UiPluginHost::openChatImportModal() {
  if (!import_modal_) return;
  bool signed_in = false;
  if (auto c = host_ctrl_.lock()) signed_in = c->accountSnapshot().signed_in;
  openChatImportModalState(import_modal_, utf::utf8ToWide(bridge_.activeWorkspaceUtf8()), signed_in);
  bridge_.requestRecompose();
}

void UiPluginHost::closeChatImportModal() {
  closeChatImportModalState(import_modal_);
  bridge_.requestRecompose();
}

bool UiPluginHost::isChatImportModalOpen() const noexcept {
  return isChatImportModalStateOpen(import_modal_);
}

void UiPluginHost::renderChatImportModal(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  renderChatImportModalDialog(import_modal_, ctrl, pal);
}

}  // namespace dsh::ui
