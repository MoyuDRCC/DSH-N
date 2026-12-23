#include "ui/views/chat/hero_controls_view.h"

#include "base/utf.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/state/session_log_ops.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/settings/settings_views.h"
#include "ui/views/inspect/inspect_views.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwctype>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

bool containsCi(std::wstring_view hay, std::wstring_view ndl) {
  if (ndl.empty()) return true;
  auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(),
                        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  return it != hay.end();
}

int fuzzyMatchScore(std::wstring_view hay, std::wstring_view ndl) {
  if (ndl.empty()) return 100;
  auto eq = [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); };
  if (hay.size() >= ndl.size()) {
    bool pref = true;
    for (size_t i = 0; i < ndl.size(); ++i) {
      if (!eq(hay[i], ndl[i])) { pref = false; break; }
    }
    if (pref) return (hay.size() == ndl.size()) ? 1000 : 850;
  }
  auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(), eq);
  if (it != hay.end()) return 600;
  size_t qi = 0;
  int score = 200;
  for (size_t hi = 0; hi < hay.size() && qi < ndl.size(); ++hi) {
    if (eq(hay[hi], ndl[qi])) {
      if (hi == 0 || hay[hi - 1] == L'-' || hay[hi - 1] == L'_' || hay[hi - 1] == L'/' || hay[hi - 1] == L' ') {
        score += 18;
      }
      ++qi;
    }
  }
  return (qi == ndl.size()) ? score : -1;
}

// 统一悬停行包装（对齐原版 Menu.module.css：r12、padding 0 8、gap 6、选中无灰底仅靠键盘高亮态着色）
void renderMenuRow(bool highlighted,
                   bool danger,
                   const DshPalette& pal,
                   float height,
                   std::function<void()> onClick,
                   el::Slot content) {
  const el::Color hover_bg = danger ? pal.hover_danger : pal.bg_hover;
  const el::Color rest_bg = highlighted ? pal.bg_hover : el::Color(0u);
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().fillMaxWidth().fixedHeight(height).padding(8.f, 0.f).gapSize(6.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
      rest_bg, hover_bg, 12.f, el::Color(0u), 0.f,
      [onClick = std::move(onClick)](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (onClick) onClick();
          ev.stop();
          return true;
        }
        return false;
      },
      std::move(content));
}

// 统一触发胶囊（用于工作区 / 权限 / 模型选择器）；消费左键按下防止冒泡误触发 Hero 跃水鲸鱼动画
void renderTriggerChip(bool active,
                       const DshPalette& pal,
                       float gap,
                       el::Slot content) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().fixedHeight(28.f).padding(8.f, 0.f).gapSize(gap).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
      active ? pal.bg_hover : el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
      [](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          ev.stop();
          return true;
        }
        return false;
      },
      std::move(content));
}

// 为同名工作区生成最短唯一路径后缀（逐级向上增长父目录段，对齐原版 path-suffix.ts）
std::unordered_map<std::string, std::wstring> buildDistinguishingSuffixes(
    const std::vector<compat::WorkspaceRecord>& list) {
  std::unordered_map<std::string, std::vector<std::string>> by_title;
  for (const auto& ws : list) {
    const std::string key = ws.title.empty() ? ws.path : ws.title;
    by_title[key].push_back(ws.path);
  }
  auto splitParents = [](const std::string& raw) {
    std::vector<std::wstring> segs;
    std::wstring w = utf::utf8ToWide(raw);
    for (wchar_t& c : w) {
      if (c == L'\\') c = L'/';
    }
    while (!w.empty() && w.back() == L'/') w.pop_back();
    size_t start = 0;
    while (start < w.size()) {
      const size_t slash = w.find(L'/', start);
      const std::wstring part = (slash == std::wstring::npos) ? w.substr(start) : w.substr(start, slash - start);
      if (!part.empty() && part != L"ssh:") segs.push_back(part);
      if (slash == std::wstring::npos) break;
      start = slash + 1;
    }
    if (!segs.empty()) segs.pop_back();  // 去掉末段叶目录，仅保留父路径链
    return segs;
  };
  std::unordered_map<std::string, std::wstring> out;
  for (const auto& [title, paths] : by_title) {
    if (paths.size() <= 1) continue;
    std::vector<std::vector<std::wstring>> chains;
    chains.reserve(paths.size());
    size_t max_depth = 0;
    for (const auto& p : paths) {
      chains.push_back(splitParents(p));
      max_depth = std::max(max_depth, chains.back().size());
    }
    for (size_t i = 0; i < paths.size(); ++i) {
      const auto& chain = chains[i];
      if (chain.empty()) continue;
      for (size_t depth = 1; depth <= max_depth; ++depth) {
        auto makeTail = [](const std::vector<std::wstring>& ch, size_t d) {
          const size_t take = std::min(d, ch.size());
          std::wstring res;
          for (size_t k = ch.size() - take; k < ch.size(); ++k) {
            if (!res.empty()) res.push_back(L'/');
            res += ch[k];
          }
          return res;
        };
        const std::wstring cand = makeTail(chain, depth);
        bool unique = true;
        for (size_t j = 0; j < paths.size(); ++j) {
          if (i == j) continue;
          if (makeTail(chains[j], depth) == cand) {
            unique = false;
            break;
          }
        }
        if (unique || depth == max_depth) {
          out[paths[i]] = (depth < chain.size() ? L"…/" : L"") + cand;
          break;
        }
      }
    }
  }
  return out;
}

std::wstring_view effortDisplayLabel(std::string_view effort, bool en) noexcept {
  if (effort.empty()) return en ? L"Provider default" : L"提供商默认";
  if (effort == "off") return en ? L"Off" : L"关闭";
  if (effort == "minimal") return en ? L"Minimal" : L"极低";
  if (effort == "low") return en ? L"Low" : L"低";
  if (effort == "medium") return en ? L"Medium" : L"中";
  if (effort == "high") return en ? L"High" : L"高";
  if (effort == "xhigh") return en ? L"Extra High" : L"超高";
  if (effort == "max") return en ? L"Max" : L"极高";
  return {};
}

void emitMenuText(std::wstring_view text, float size, el::TokenId col, int weight = 400,
                  bool mono = false, bool one_line = false, el::Modifier mod = {}, float line_h = 0.f) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.weight = weight;
  f.lineHeight = (line_h > 0.f) ? line_h : ((size >= 13.f) ? 20.f : 16.f);
  el::ui::TextProps tp{text, ftok, col};
  tp.fontSpec = &f;
  if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

// 模型选择器徽章胶囊（严格对齐原版 listing.ts 四态 tone：neutral / info / success / warning）
void renderModelBadgeTag(std::wstring_view text, std::string_view tone, const DshPalette& pal) {
  if (text.empty()) return;
  el::Color bg = pal.bg_subtle;
  el::TokenId fg_tok = el::Tk::kColorTextSecondary;
  if (tone == "info") {
    bg = pal.bg_preview_badge;
    fg_tok = el::Tk::kColorPrimary;
  } else if (tone == "success") {
    bg = pal.success.withAlpha(0.14f);
    fg_tok = el::Tk::kColorSuccess;
  } else if (tone == "warning") {
    bg = pal.warning.withAlpha(0.16f);
    fg_tok = warnLabelToken();
  }
  el::ui::Row(
      el::Mod().fixedHeight(18.f).padding(5.f, 0.f).radius(6.f).background(bg).alignItems(el::Align::Center),
      [&]() {
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = 10.5f;
        bf.weight = 500;
        bf.lineHeight = 14.f;
        el::ui::TextProps tp{text, el::Tk::kFontBase, fg_tok};
        tp.fontSpec = &bf;
        tp.maxLines = 1;
        el::ui::Text(tp);
      });
}

}  // namespace

void renderWorkspacePicker(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           float max_label_w) {
  const auto& workspaces = ctrl->knownWorkspaces();
  const std::wstring active_path = ctrl->activeWorkspacePath();
  const bool has_ws = !active_path.empty();
  const std::wstring active_label =
      has_ws ? ctrl->activeWorkspaceDisplayName()
             : std::wstring(ctrl->tr(L"选择工作区", L"Choose workspace"));

  el::ui::Key(0xD510u, [&]() {
    struct HeroMarksCache {
      uint64_t contrib_gen = 0;
      std::wstring active_path;
      std::string active_ws_id;
      std::vector<plugin::WorkspaceMarkItem> marks;
    };
    auto open_st = el::ui::UseState(false);
    auto query_st = el::ui::UseState(std::wstring{});
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());
    auto marks_cache = el::ui::UseMemo<std::shared_ptr<HeroMarksCache>>(
        1u, []() { return std::make_shared<HeroMarksCache>(); });

    el::ui::PopoverProps pp;
    pp.placement = el::Placement::BelowStart;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 4.f;
    pp.paddingY = 4.f;
    pp.anchorMargin = 4.f;
    pp.autoClose = true;
    pp.width = 280.f;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };
    pp.onOpenChange = [open_st, query_st](bool open) mutable {
      open_st.set(open);
      if (!open && !query_st.peek().empty()) query_st.set({});
    };

    el::ui::Popover(
        pp,
        [&]() {
          renderTriggerChip(open_st.get(), pal, 5.f, [&]() {
            const DshIcon ws_ic = ctrl->isActiveWorkspaceRemote()
                                      ? DshIcon::TerminalPrompt
                                      : (has_ws ? DshIcon::FolderOpen : DshIcon::FolderClosed);
            renderDshIcon(ws_ic, 15.f, pal.text_primary);
            emitMenuText(active_label, 13.f, el::Tk::kColorTextPrimary, 500, false, true,
                         el::Mod().maxSize(std::clamp(max_label_w, 48.f, 360.f), 20.f));
            // 缓存 Hero 当前工作区的插件标记（按 contribution generation、活跃路径与工作区 ID 失效），避免稳态帧重复锁查询
            if (has_ws) {
              if (auto cstore = ctrl->uiPluginHost().uiContributions();
                  cstore && cstore->hasAnyWorkspaceMarks()) {
                const std::string active_key = normalizeWorkspacePathKey(utf::wideToUtf8(active_path));
                std::string active_ws_id;
                for (const auto& ws : workspaces) {
                  if (normalizeWorkspacePathKey(ws.path) == active_key) {
                    active_ws_id = ws.id;
                    break;
                  }
                }
                const uint64_t cgen = cstore->generation();
                if (marks_cache->contrib_gen != cgen || marks_cache->active_path != active_path ||
                    marks_cache->active_ws_id != active_ws_id) {
                  marks_cache->contrib_gen = cgen;
                  marks_cache->active_path = active_path;
                  marks_cache->active_ws_id = active_ws_id;
                  marks_cache->marks = cstore->workspaceMarksFor(active_ws_id, active_key);
                }
                renderWorkspaceMarks(marks_cache->marks, pal, ctrl->isEnglish(), 0x4857534D00ULL,
                                     12.5f, el::Placement::BelowCenter);
              } else if (marks_cache->contrib_gen != 0) {
                marks_cache->contrib_gen = 0;
                marks_cache->active_ws_id.clear();
                marks_cache->marks.clear();
              }
            }
            renderAnimatedChevron(open_st.get(), 11.f, pal.text_muted);
          });
        },
        [&]() {
          const auto suffixes = buildDistinguishingSuffixes(workspaces);
          const std::wstring q = query_st.get();
          const bool show_search = workspaces.size() > 1;

          el::ui::Column(el::Mod().fillMaxWidth().gapSize(3.f), [&]() {
            // React 座位：Hero 工作区、目录流与工作区选择器目录流
            ctrl->uiPluginHost().renderSeat(pal,
                "conversation.hero.workspace,conversation.hero.workspace.directoryFlow,workspace.picker.directoryFlow", 36.f);
            if (show_search) {
              el::ui::Key(0xD51001u, [&]() {
                el::ui::InputProps si;
                si.value = q;
                si.placeholder = ctrl->tr(L"搜索工作区…", L"Search workspaces…");
                si.size = el::ControlSize::Sm;
                si.clearable = true;
                si.onChange = [query_st](std::wstring v) mutable { query_st.set(std::move(v)); };
                el::ui::Input(si, el::Mod().fillMaxWidth());
              });
            }

            // 滚动区：最多展示约 6~7 行工作区，底部“添加工作区”始终吸底固定
            el::ui::Scroll(
                el::ui::ScrollProps{},
                el::Mod().fillMaxWidth().maxSize(272.f, 238.f),
                [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
                    const std::string active_key =
                        has_ws ? normalizeWorkspacePathKey(utf::wideToUtf8(active_path)) : std::string{};
                    int shown = 0;
                    for (const auto& ws : workspaces) {
                      const std::wstring wp = utf::utf8ToWide(ws.path);
                      const std::wstring lbl = ws.title.empty() ? formatWorkspaceDisplayLabel(ws.path)
                                                                : utf::utf8ToWide(ws.title);
                      if (!containsCi(lbl, q) && !containsCi(wp, q)) continue;
                      ++shown;
                      const bool is_sel = has_ws && (normalizeWorkspacePathKey(ws.path) == active_key);
                      const bool is_ssh_ws = ws.path.starts_with("ssh://");
                      const auto sit = suffixes.find(ws.path);
                      const std::wstring suffix = (sit != suffixes.end()) ? sit->second : std::wstring{};

                      auto emitWsRow = [&]() {
                        renderMenuRow(
                            false, false, pal, 34.f,
                            [ctrl, hide_fn, path_u8 = ws.path]() {
                              if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                              ctrl->switchActiveWorkspace(path_u8);
                            },
                            [&]() {
                              renderDshIcon(is_ssh_ws ? DshIcon::TerminalPrompt : DshIcon::FolderClosed, 14.f,
                                            pal.text_secondary);
                              emitMenuText(lbl, 13.f, el::Tk::kColorTextPrimary, 400, false, true, el::Mod().growWeight(1.f));
                              if (!suffix.empty()) emitMenuText(suffix, 11.5f, el::Tk::kColorTextPlaceholder, 400, false, true);
                              if (is_sel) renderVecIcon(L"check", 14.f, pal.text_primary);
                            });
                      };
                      el::ui::Key(std::hash<std::string>{}("wsp:" + ws.path), [&]() {
                        if (!suffix.empty()) renderDshTooltip(wp, el::Placement::RightCenter, emitWsRow, {}, 400);
                        else emitWsRow();
                      });
                    }
                    if (shown == 0) {
                      el::ui::Box(el::Mod().fillMaxWidth().padding(8.f, 6.f), [&]() {
                        emitMenuText(ctrl->tr(L"未匹配到工作区", L"No matching workspaces"), 13.f, el::Tk::kColorTextPlaceholder);
                      });
                    }
                  });
                });

            el::ui::Box(el::Mod().fillMaxWidth().padding(8.f, 3.f), [&]() {
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
            });
            renderMenuRow(
                false, false, pal, 34.f,
                [ctrl, hide_fn]() {
                  if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                  ctrl->pickAndAddWorkspaceFolder();
                },
                [&]() {
                  renderVecIcon(L"plus", 14.f, pal.text_secondary);
                  emitMenuText(ctrl->tr(L"添加工作区文件夹…", L"Add workspace folder…"), 13.f, el::Tk::kColorTextPrimary);
                });
            renderMenuRow(
                false, false, pal, 34.f,
                [ctrl, hide_fn]() {
                  if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                  ctrl->openSshWorkspaceModal();
                },
                [&]() {
                  renderDshIcon(DshIcon::TerminalPrompt, 14.f, pal.text_secondary);
                  emitMenuText(ctrl->tr(L"连接远程 SSH 工作区…", L"Connect remote SSH workspace…"), 13.f, el::Tk::kColorTextPrimary);
                });
          });
        });
  });
}

float measurePermissionPickerWidth(const std::shared_ptr<AppController>& ctrl, bool compact) {
  // 触发芯片内边距 8×2 + 15px 图标 + 4px 间距 + 11px 下拉箭头（紧凑态仅隐藏文案，保留下拉箭头）
  constexpr float kCompactW = 16.f + 15.f + 4.f + 11.f;
  if (compact) return kCompactW;

  const bool auto_review_on = ctrl->pluginManager().isActive("auto-review");
  const std::string pmode = ctrl->activeSessionPermissionMode();
  std::wstring_view perm_lbl = ctrl->tr(L"工作区内修改", L"Workspace Write");
  if (pmode == "read-only") perm_lbl = ctrl->tr(L"仅可查看", L"Read Only");
  else if (pmode == "auto" && auto_review_on) perm_lbl = ctrl->tr(L"自动审查", L"Auto review");
  else if (pmode == "danger-full-access" || (pmode == "auto" && !auto_review_on)) perm_lbl = ctrl->tr(L"完全权限", L"Full access");
  else if (pmode == "custom") perm_lbl = ctrl->tr(L"自定义权限", L"Custom");

  el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
  pf.size = 13.f;
  pf.weight = 500;
  const float lbl_w = std::ceil(el::shaper().measure(std::wstring(perm_lbl), pf, el::kInfinity, false).width);
  return kCompactW + lbl_w + 4.f;
}

void renderPermissionPicker(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            bool compact) {
  const bool auto_review_on = ctrl->pluginManager().isActive("auto-review");
  const std::string pmode = ctrl->activeSessionPermissionMode();
  DshIcon perm_icon = DshIcon::PermWorkspaceWrite;
  std::wstring_view perm_lbl = ctrl->tr(L"工作区内修改", L"Workspace Write");
  if (pmode == "read-only") {
    perm_icon = DshIcon::PermReadOnly;
    perm_lbl = ctrl->tr(L"仅可查看", L"Read Only");
  } else if (pmode == "auto" && auto_review_on) {
    perm_icon = DshIcon::PermAutoReview;
    perm_lbl = ctrl->tr(L"自动审查", L"Auto review");
  } else if (pmode == "danger-full-access" || (pmode == "auto" && !auto_review_on)) {
    perm_icon = DshIcon::PermFullAccess;
    perm_lbl = ctrl->tr(L"完全权限", L"Full access");
  } else if (pmode == "custom") {
    perm_icon = DshIcon::PermWorkspaceWrite;
    perm_lbl = ctrl->tr(L"自定义权限", L"Custom");
  }

  // 对齐原版 PermissionSelect.tsx：含 read-only / workspace-write / auto (EXP) / danger-full-access 四档
  struct PermOption {
    const char* value;
    DshIcon icon;
    const wchar_t* label_zh;
    const wchar_t* label_en;
    bool risky;
    bool experimental;
  };
  static constexpr PermOption kOptions[] = {
      {"read-only", DshIcon::PermReadOnly, L"仅可查看", L"Read Only", false, false},
      {"workspace-write", DshIcon::PermWorkspaceWrite, L"工作区内修改", L"Workspace Write", false, false},
      {"auto", DshIcon::PermAutoReview, L"自动审查", L"Auto review", false, true},
      {"danger-full-access", DshIcon::PermFullAccess, L"完全权限", L"Full access", true, false},
  };

  el::ui::Key(0xD511u, [&]() {
    auto open_st = el::ui::UseState(false);
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());
    auto confirm_open = el::ui::UseState(false);
    auto auto_confirm_open = el::ui::UseState(false);
    auto auto_ack = el::ui::UseState(false);

    el::ui::PopoverProps pp;
    pp.placement = el::Placement::AboveStart;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 4.f;
    pp.paddingY = 4.f;
    pp.anchorMargin = 4.f;
    pp.autoClose = true;
    pp.width = 212.f;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };
    pp.onOpenChange = [open_st](bool open) mutable { open_st.set(open); };

    el::ui::Key(0xD51101u, [&]() {
      el::ui::Popover(
          pp,
          [&]() {
            const std::wstring perm_tip =
                compact
                    ? (std::wstring(perm_lbl) + L" · " +
                       std::wstring(ctrl->tr(L"选择工具执行权限", L"Choose tool permission preset")))
                    : std::wstring(ctrl->tr(L"选择工具执行权限", L"Choose tool permission preset"));
            renderDshTooltip(
                perm_tip,
                el::Placement::AboveCenter,
                [&]() {
                  renderTriggerChip(open_st.get(), pal, 4.f, [&]() {
                    renderDshIcon(perm_icon, 15.f, pal.text_secondary);
                    if (!compact) {
                      el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                      pf.size = 13.f;
                      pf.weight = 500;
                      el::ui::TextProps tp{perm_lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                      tp.fontSpec = &pf;
                      el::ui::Text(tp);
                    }
                    // 对齐原版 PermissionSelect.module.css：窄宽收拢文字时始终保留下拉指示箭头
                    renderAnimatedChevron(open_st.get(), 11.f, pal.text_muted);
                  });
                },
                {}, 500, open_st.get());
          },
          [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
              // React 座位：conversation.input.permission（权限选择项）
              ctrl->uiPluginHost().renderSeat(pal, "conversation.input.permission", 36.f);
              for (const auto& opt : kOptions) {
                if (std::string_view(opt.value) == "auto" && !auto_review_on) continue;
                const bool is_sel = (pmode == opt.value);
                renderMenuRow(
                    false, opt.risky, pal, 34.f,
                    [ctrl, hide_fn, confirm_open, auto_confirm_open, val = std::string(opt.value),
                     risky = opt.risky, experimental = opt.experimental, is_sel]() mutable {
                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                      if (is_sel) return;
                      if (risky) confirm_open.set(true);
                      else if (experimental) auto_confirm_open.set(true);
                      else ctrl->setSandboxMode(val);
                    },
                    [&]() {
                      renderDshIcon(opt.icon, 14.f,
                                    opt.risky ? pal.danger : pal.text_secondary);
                      el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                      lf.size = 13.f;
                      lf.lineHeight = 20.f;
                      lf.weight = 400;
                      el::ui::TextProps lp{ctrl->tr(opt.label_zh, opt.label_en), el::Tk::kFontBase,
                                           opt.risky ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary};
                      lp.fontSpec = &lf;
                      lp.maxLines = 1;
                      lp.ellipsis = true;
                      el::ui::Text(lp, el::Mod().growWeight(1.f));
                      if (opt.experimental) {
                        el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                        ef.size = 8.5f;
                        ef.lineHeight = 10.f;
                        ef.weight = 500;
                        el::ui::TextProps ep{L"EXP", el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                        ep.fontSpec = &ef;
                        el::ui::Text(ep);
                      }
                      if (is_sel) renderVecIcon(L"check", 14.f, pal.text_primary);
                    });
              }
            });
          });
    });

    // 高危「完全权限」二次风险确认对话框
    el::ui::Key(0xD51102u, [&]() {
      renderFullAccessRiskDialog(
          ctrl, confirm_open.get(), false,
          [confirm_open]() mutable { confirm_open.set(false); },
          [ctrl, confirm_open]() mutable {
            confirm_open.set(false);
            ctrl->setSandboxMode("danger-full-access");
          });
    });

    // 实验性「自动审查 (auto)」权限风险确认对话框
    el::ui::Key(0xD51103u, [&]() {
      el::ui::DialogProps adp;
      adp.title = ctrl->tr(L"启用实验性「自动审查」模式", L"Enable experimental Auto review mode");
      adp.width = 430.f;
      adp.onClose = [auto_confirm_open, auto_ack]() mutable {
        auto_confirm_open.set(false);
        auto_ack.set(false);
      };
      el::ui::Dialog(
          adp,
          [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
              el::ui::Text(
                  el::ui::TextProps{
                      ctrl->tr(L"自动审查模式会结合内置规则自动评估并放行低风险变更，仅在检测到高风险命令时中断确认。该模式仍在实验阶段，请谨慎启用。",
                               L"Auto review evaluates tool calls automatically and only prompts on high-risk actions. This mode is experimental."),
                      el::Tk::kFontBase, el::Tk::kColorTextRegular},
                  el::Mod().fillMaxWidth());
              el::ui::CheckboxProps ck;
              ck.checked = auto_ack.get();
              ck.label = ctrl->tr(L"我已知晓实验性自动审查可能自动执行常规命令的风险",
                                  L"I acknowledge the risks of experimental auto-approved commands");
              ck.onChange = [auto_ack](bool v) mutable { auto_ack.set(v); };
              el::ui::Checkbox(ck);
            });
          },
          auto_confirm_open.get(),
          [&]() {
            el::ui::Row(el::Mod().gapSize(8.f), [&]() {
              el::ui::ButtonProps cancel;
              cancel.label = ctrl->tr(L"取消", L"Cancel");
              cancel.onClick = [auto_confirm_open, auto_ack]() mutable {
                auto_confirm_open.set(false);
                auto_ack.set(false);
              };
              el::ui::Button(cancel);

              el::ui::ButtonProps ok;
              ok.label = ctrl->tr(L"启用自动审查", L"Enable Auto review");
              ok.type = el::ui::ButtonType::Primary;
              ok.disabled = !auto_ack.get();
              ok.onClick = [ctrl, auto_confirm_open, auto_ack]() mutable {
                auto_confirm_open.set(false);
                auto_ack.set(false);
                ctrl->setSandboxMode("auto");
              };
              el::ui::Button(ok);
            });
          });
    });
  });
}

float measureModelEffortPickerWidth(const std::shared_ptr<AppController>& ctrl, bool compact) {
  // 触发芯片内边距 8×2 + 15px 图标 + 4px 间距 + 11px 下拉箭头（紧凑态保留下拉箭头）
  if (compact) return 16.f + 15.f + 4.f + 11.f;

  const bool en = ctrl->isEnglish();
  const std::wstring cur_model_name = ctrl->currentModelDisplayName();
  std::wstring cur_badge_text;
  std::string cur_badge_tone;
  const bool has_cur_badge = ctrl->currentModelBadge(cur_badge_text, cur_badge_tone);
  const auto cur_sel = ctrl->activeModelSelection();
  const std::wstring_view cur_effort_lbl = effortDisplayLabel(cur_sel.reasoning_effort, en);

  float w = 16.f + 11.f;
  if (has_cur_badge && !cur_badge_text.empty()) {
    el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
    bf.size = 10.5f;
    bf.weight = 500;
    const float bw = std::ceil(el::shaper().measure(cur_badge_text, bf, el::kInfinity, false).width);
    w += (bw + 10.f) + 4.f;
  }
  el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
  mf.size = 13.f;
  mf.weight = 400;
  const float name_w = std::min(240.f, std::ceil(el::shaper().measure(cur_model_name, mf, el::kInfinity, false).width));
  w += name_w + 4.f;
  if (!cur_effort_lbl.empty() && !cur_sel.reasoning_effort.empty() && cur_sel.reasoning_effort != "off") {
    const float eff_w = std::ceil(el::shaper().measure(std::wstring(cur_effort_lbl), mf, el::kInfinity, false).width);
    w += eff_w + 4.f;
  }
  return w;
}

void renderModelEffortPicker(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             bool compact) {
  const bool en = ctrl->isEnglish();
  const std::wstring cur_model_name = ctrl->currentModelDisplayName();
  std::wstring cur_badge_text;
  std::string cur_badge_tone;
  const bool has_cur_badge = ctrl->currentModelBadge(cur_badge_text, cur_badge_tone);
  const auto cur_sel = ctrl->activeModelSelection();
  const std::string cur_provider = cur_sel.provider;
  const std::string cur_model = cur_sel.model;
  const std::string cur_effort = cur_sel.reasoning_effort;
  const std::wstring_view cur_effort_lbl = effortDisplayLabel(cur_effort, en);

  el::ui::Key(0xD512u, [&]() {
    auto open_st = el::ui::UseState(false);
    auto pane_st = el::ui::UseState(0);  // 0=一级总览, 1=按提供商分组模型列表, 2=推理强度列表, 3=团队面板
    auto query_st = el::ui::UseState(std::wstring{});
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());

    el::ui::PopoverProps pp;
    pp.placement = el::Placement::AboveEnd;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 4.f;
    pp.paddingY = 4.f;
    pp.anchorMargin = 8.f;
    pp.autoClose = true;
    pp.width = 292.f;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };
    pp.onOpenChange = [open_st, pane_st, query_st](bool open) mutable {
      open_st.set(open);
      if (!open) {
        pane_st.set(0);
        if (!query_st.peek().empty()) query_st.set({});
      }
    };

    el::ui::Popover(
        pp,
        [&]() {
          const std::wstring model_tip =
              (!cur_effort_lbl.empty() && cur_effort != "off")
                  ? (cur_model_name + L" · " + std::wstring(cur_effort_lbl))
                  : cur_model_name;
          renderDshTooltip(
              model_tip,
              el::Placement::AboveCenter,
              [&]() {
                renderTriggerChip(open_st.get(), pal, 4.f, [&]() {
                  if (compact) {
                    renderDshIcon(DshIcon::DatabaseModels, 15.f, pal.text_secondary);
                  } else {
                    // 对齐原版 ModelSelect.tsx：触发按钮中徽章位于模型名称之前
                    if (has_cur_badge) {
                      renderModelBadgeTag(cur_badge_text, cur_badge_tone, pal);
                    }
                    emitMenuText(cur_model_name, 13.f, el::Tk::kColorTextSecondary, 400, false, true, el::Mod().maxSize(240.f, 20.f));
                    if (!cur_effort_lbl.empty() && !cur_effort.empty() && cur_effort != "off") {
                      emitMenuText(cur_effort_lbl, 13.f, el::Tk::kColorTextPlaceholder);
                    }
                  }
                  // 对齐原版 ModelSelect.tsx：紧凑图标态同样保留下拉指示箭头
                  renderAnimatedChevron(open_st.get(), 11.f, pal.text_muted);
                });
              },
              {}, 500, open_st.get());
        },
        [&]() {
          // React 座位：模型选择器主体、选项、面板、标签与团队图标
          ctrl->uiPluginHost().renderSeat(pal,
              "conversation.input.model,conversation.input.model.model,conversation.input.model.options,conversation.input.model.pane,conversation.input.model.label,conversation.input.model.teamIcon", 36.f);
          const int pane = pane_st.get();
          el::ui::Key(0xD51210u + static_cast<uint32_t>(std::clamp(pane, 0, 8)), [&]() {
            if (pane == 0) {
              // 一级面板：模型 + 推理等级 + 智能体团队协作（对齐 ModelSelect.module.css .cell）
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
                renderMenuRow(
                    false, false, pal, 34.f,
                    [pane_st]() mutable { pane_st.set(1); },
                    [&]() {
                      emitMenuText(ctrl->tr(L"模型", L"Model"), 13.f, el::Tk::kColorTextPrimary);
                      el::ui::Box(el::Mod().growWeight(1.f));
                      emitMenuText(cur_model_name, 13.f, el::Tk::kColorTextPlaceholder, 400, false, true, el::Mod().maxSize(156.f, 20.f));
                      if (has_cur_badge) {
                        renderModelBadgeTag(cur_badge_text, cur_badge_tone, pal);
                      }
                      renderDshIcon(DshIcon::ChevronRight, 12.f, pal.text_tertiary);
                    });

                if (!ctrl->effortSelectOptions().empty()) {
                  renderMenuRow(
                      false, false, pal, 34.f,
                      [pane_st]() mutable { pane_st.set(2); },
                      [&]() {
                        emitMenuText(ctrl->tr(L"推理等级", L"Reasoning effort"), 13.f, el::Tk::kColorTextPrimary);
                        el::ui::Box(el::Mod().growWeight(1.f));
                        emitMenuText(cur_effort_lbl.empty() ? ctrl->tr(L"默认", L"Default") : cur_effort_lbl,
                                     13.f, el::Tk::kColorTextPlaceholder);
                        renderDshIcon(DshIcon::ChevronRight, 12.f, pal.text_tertiary);
                      });
                }

                renderModelMenuTeamRow(ctrl, pal, [pane_st]() mutable { pane_st.set(3); });
              });
              return;
            }

            if (pane == 3) {
              renderModelMenuTeamPane(
                  ctrl, pal,
                  [pane_st]() mutable { pane_st.set(0); },
                  [hide_fn]() {
                    if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                  });
              return;
            }

            if (pane == 1) {
              const auto groups = ctrl->modelProviderGroups();
              const std::wstring q = query_st.get();
              auto kb_idx = el::ui::UseState<int>(0);
              auto kb_moved = el::ui::UseState(false);

              struct FilteredGroup {
                std::wstring provider_name;
                std::vector<const ModelChoiceItem*> models;
              };
              struct FlatModelRef {
                std::string provider_id;
                std::string model_id;
              };
              std::vector<FilteredGroup> filtered_groups;
              std::vector<FlatModelRef> flat_models;
              size_t total_models = 0;
              for (const auto& g : groups) {
                total_models += g.models.size();
                std::vector<std::pair<int, const ModelChoiceItem*>> scored;
                for (const auto& m : g.models) {
                  const int s = std::max({fuzzyMatchScore(m.display_name, q),
                                          fuzzyMatchScore(utf::utf8ToWide(m.model_id), q),
                                          fuzzyMatchScore(g.provider_name, q) / 2});
                  if (s > 0) scored.emplace_back(s, &m);
                }
                if (scored.empty()) continue;
                if (!q.empty()) {
                  std::stable_sort(scored.begin(), scored.end(),
                                   [](const auto& a, const auto& b) { return a.first > b.first; });
                }
                FilteredGroup fg;
                fg.provider_name = g.provider_name;
                for (const auto& [_, m] : scored) {
                  fg.models.push_back(m);
                  // 保证 flat_models 与分组渲染顺序完全一致，消除跨组检索时键盘确认选错模型
                  flat_models.push_back({m->provider_id, m->model_id});
                }
                filtered_groups.push_back(std::move(fg));
              }
              const int clamped_kb = flat_models.empty()
                                         ? -1
                                         : std::clamp(kb_idx.get(), 0, static_cast<int>(flat_models.size()) - 1);

              auto handlePickerKeys = [ctrl, hide_fn, pane_st, query_st, kb_idx, kb_moved, flat_models](el::Event& ev) mutable -> bool {
                if (ev.type != el::EventType::KeyDown) return false;
                if (ev.vk == el::Key::kDown && !flat_models.empty()) {
                  kb_idx.set((kb_idx.peek() + 1) % static_cast<int>(flat_models.size()));
                  if (!kb_moved.peek()) kb_moved.set(true);
                  ev.stop();
                  return true;
                }
                if (ev.vk == el::Key::kUp && !flat_models.empty()) {
                  const int n = static_cast<int>(flat_models.size());
                  kb_idx.set((kb_idx.peek() - 1 + n) % n);
                  if (!kb_moved.peek()) kb_moved.set(true);
                  ev.stop();
                  return true;
                }
                if (ev.vk == el::Key::kEscape || (ev.vk == el::Key::kTab && ev.shift)) {
                  // Shift+Tab 与 Esc 均返回上一级并清空检索词（对齐原版 ModelSelect.tsx）
                  pane_st.set(0);
                  query_st.set({});
                  kb_moved.set(false);
                  ev.stop();
                  return true;
                }
                if ((ev.vk == el::Key::kEnter || (ev.vk == el::Key::kTab && !ev.shift)) && !flat_models.empty()) {
                  const int idx = std::clamp(kb_idx.peek(), 0, static_cast<int>(flat_models.size()) - 1);
                  if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                  // 切换模型时若新模型兼容当前思考强度则保留，否则回落到该模型默认档位
                  ctrl->setModelSelection(flat_models[static_cast<size_t>(idx)].provider_id,
                                          flat_models[static_cast<size_t>(idx)].model_id,
                                          {}, /*preserve_effort_if_compatible=*/true);
                  ev.stop();
                  return true;
                }
                return false;
              };

              el::ui::Column(
                  el::Mod().fillMaxWidth().gapSize(2.f),
                  handlePickerKeys,
                  [&]() {
                    renderMenuRow(
                        false, false, pal, 34.f,
                        [pane_st, query_st]() mutable {
                          pane_st.set(0);
                          query_st.set({});
                        },
                        [&]() {
                          renderDshIcon(DshIcon::ChevronLeft, 14.f, pal.text_secondary);
                          emitMenuText(ctrl->tr(L"模型", L"Model"), 13.f, el::Tk::kColorTextPrimary, 500);
                        });

                    if (total_models > 4) {
                      el::ui::Key(0xD51220u, [&]() {
                        el::ui::InputProps si;
                        si.value = q;
                        si.placeholder = ctrl->tr(L"搜索模型 (↑↓ 切换，Enter 确认)…", L"Search models (↑↓, Enter)…");
                        si.size = el::ControlSize::Sm;
                        si.clearable = true;
                        si.autoFocus = true;
                        si.onChange = [query_st, kb_idx, kb_moved](std::wstring v) mutable {
                          const bool cleared = v.empty();
                          query_st.set(std::move(v));
                          kb_idx.set(0);
                          if (cleared && kb_moved.peek()) kb_moved.set(false);
                        };
                        // 单行 Input 会消费 Enter，直接将键盘导航委托给 onKeyDown
                        si.onKeyDown = handlePickerKeys;
                        el::ui::Input(si, el::Mod().fillMaxWidth());
                      });
                    }

                    el::ui::Box(el::Mod().fillMaxWidth().padding(8.f, 2.f), [&]() {
                      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
                    });
                    el::ui::Scroll(
                        el::ui::ScrollProps{},
                        el::Mod().fillMaxWidth().maxSize(284.f, 260.f),
                        [&]() {
                          el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
                            int flat_cursor = 0;
                            for (const auto& fg : filtered_groups) {
                              el::ui::Row(
                                  el::Mod().fillMaxWidth().padding(7.f, 4.f, 7.f, 2.f).gapSize(6.f).alignItems(el::Align::Center),
                                  [&]() {
                                    emitMenuText(fg.provider_name, 11.f, el::Tk::kColorTextPlaceholder, 500, false, true, el::Mod().growWeight(1.f), 16.f);
                                    emitMenuText(std::to_wstring(fg.models.size()), 10.5f, el::Tk::kColorTextDisabled, 400, true, false, {}, 16.f);
                                  });

                              for (const auto* m : fg.models) {
                                const int my_idx = flat_cursor++;
                                const bool is_sel = (m->provider_id == cur_provider && m->model_id == cur_model);
                                const bool is_kb = (my_idx == clamped_kb && (!q.empty() || kb_moved.get()));
                                renderMenuRow(
                                    is_kb, false, pal, 34.f,
                                    [ctrl, hide_fn, pid = m->provider_id, mid = m->model_id]() {
                                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                                      ctrl->setModelSelection(pid, mid, {}, /*preserve_effort_if_compatible=*/true);
                                    },
                                    [&]() {
                                      // 对齐原版 ModelSelect.tsx：下拉菜单项中徽章位于模型名称之后
                                      el::ui::Row(
                                          el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center),
                                          [&]() {
                                            emitMenuText(m->display_name, 13.f, el::Tk::kColorTextPrimary, 400, false, true, el::Mod().maxSize(210.f, 18.f), 18.f);
                                            if (!m->badge_text.empty()) {
                                              renderModelBadgeTag(m->badge_text, m->badge_tone, pal);
                                            }
                                          });
                                      if (is_sel) renderVecIcon(L"check", 14.f, pal.text_primary);
                                    });
                              }
                            }
                            if (flat_cursor == 0) {
                              el::ui::Column(el::Mod().fillMaxWidth().padding(8.f, 10.f).gapSize(6.f), [&]() {
                                el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                                ef.size = 12.f;
                                el::ui::TextProps ep{
                                    total_models == 0
                                        ? ctrl->tr(L"尚未配置可用模型", L"No models configured")
                                        : ctrl->tr(L"未匹配到模型", L"No matching models"),
                                    el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                ep.fontSpec = &ef;
                                el::ui::Text(ep);

                                if (total_models == 0) {
                                  el::ui::ButtonProps cfg_btn;
                                  cfg_btn.label = ctrl->tr(L"前往配置模型", L"Configure models");
                                  cfg_btn.size = el::ControlSize::Sm;
                                  cfg_btn.onClick = [ctrl, hide_fn]() {
                                    if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                                    ctrl->setSettingsSection(SettingsSection::Models);
                                    ctrl->setSettingsOpen(true);
                                  };
                                  el::ui::Button(cfg_btn);
                                }
                              });
                            }
                          });
                        });
                  });
              return;
            }

            // 二级面板：推理等级列表
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
              renderMenuRow(
                  false, false, pal, 34.f,
                  [pane_st]() mutable { pane_st.set(0); },
                  [&]() {
                    renderDshIcon(DshIcon::ChevronLeft, 14.f, pal.text_secondary);
                    emitMenuText(ctrl->tr(L"推理等级", L"Reasoning effort"), 13.f, el::Tk::kColorTextPrimary, 500);
                  });
              el::ui::Box(el::Mod().fillMaxWidth().padding(8.f, 3.f), [&]() {
                el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
              });
              // 首项提供「提供商默认」（空串，交由模型提供方决定），对齐原版 Provider default
              {
                const bool def_sel = cur_effort.empty();
                renderMenuRow(
                    false, false, pal, 34.f,
                    [ctrl, hide_fn]() {
                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                      ctrl->setReasoningEffort({});
                    },
                    [&]() {
                      emitMenuText(effortDisplayLabel("", en), 13.f, el::Tk::kColorTextPrimary,
                                   400, false, false, el::Mod().growWeight(1.f));
                      if (def_sel) renderVecIcon(L"check", 14.f, pal.text_primary);
                    });
              }
              for (const auto& eo : ctrl->effortSelectOptions()) {
                const std::string val_u8 = utf::wideToUtf8(eo.value);
                const bool is_sel = (val_u8 == cur_effort);
                const std::wstring_view nice_lbl = effortDisplayLabel(val_u8, en);
                renderMenuRow(
                    false, false, pal, 34.f,
                    [ctrl, hide_fn, val_u8]() {
                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                      ctrl->setReasoningEffort(val_u8);
                    },
                    [&]() {
                      emitMenuText(nice_lbl.empty() ? std::wstring_view(eo.label) : nice_lbl,
                                   13.f, el::Tk::kColorTextPrimary, 400, false, false, el::Mod().growWeight(1.f));
                      if (is_sel) renderVecIcon(L"check", 14.f, pal.text_primary);
                    });
              }
            });
          });
        });
  });
}

}  // namespace dsh::ui
