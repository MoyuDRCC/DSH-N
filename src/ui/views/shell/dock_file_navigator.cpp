#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "exec/ssh/ssh_config.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace dsh::ui {

namespace {

uint64_t fnv1a64Nav(std::wstring_view s) noexcept {
  uint64_t h = 14695981039346656037ull;
  for (wchar_t ch : s) {
    h ^= static_cast<uint64_t>(ch);
    h *= 1099511628211ull;
  }
  return h;
}

el::EventFn onNavLeftDown(std::function<void()> fn) {
  return [f = std::move(fn)](el::Event& ev) {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    if (f) f();
    ev.stop();
    return true;
  };
}

void renderNavText(std::wstring_view text,
                   float size,
                   el::TokenId color_tok,
                   int weight = 400,
                   el::Modifier mod = {},
                   bool single_line = true,
                   el::TokenId font_tok = el::Tk::kFontBase) {
  el::FontSpec fs = el::Tok::font(font_tok);
  fs.size = size;
  fs.weight = weight;
  el::ui::TextProps tp{text, font_tok, color_tok};
  tp.fontSpec = &fs;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
    tp.wrap = false;
  }
  el::ui::Text(tp, std::move(mod));
}

void revealNavPathInExplorer(const std::shared_ptr<AppController>& ctrl,
                             const std::wstring& full_path,
                             bool is_dir) {
  if (is_dir) {
    ctrl->revealWorkspaceInExplorer(utf::wideToUtf8(full_path));
    return;
  }
#ifdef _WIN32
  std::wstring norm = full_path;
  for (wchar_t& ch : norm) {
    if (ch == L'/') ch = L'\\';
  }
  const std::wstring args = L"/select,\"" + norm + L"\"";
  ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
#else
  ctrl->revealWorkspaceInExplorer(
      utf::wideToUtf8(std::filesystem::path(full_path).parent_path().wstring()));
#endif
}

void renderNavPathContextMenu(const std::shared_ptr<AppController>& ctrl,
                              std::wstring full_path,
                              bool is_dir,
                              el::Slot child,
                              el::Modifier mod = {}) {
  std::vector<el::ui::ContextMenuItem> items;
  items.push_back({L"copy", std::wstring(ctrl->tr(L"复制路径", L"Copy path")), L"copy"});
  if (!ctrl->isActiveWorkspaceRemote()) {
    items.push_back({L"reveal", std::wstring(ctrl->tr(L"在资源管理器中显示", L"Reveal in Explorer")),
                     L"folder", {}, false, true});
    items.push_back({L"open", std::wstring(ctrl->tr(L"使用系统默认应用打开", L"Open in default app")),
                     L"external-link"});
  }
  el::ui::ContextMenuProps cmp;
  cmp.items = &items;
  cmp.minWidth = 188.f;
  cmp.onCommand = [ctrl, p = std::move(full_path), is_dir](const std::wstring& cmd) {
    if (cmd == L"copy") {
      ctrl->copyTextWithToast(p, std::wstring(ctrl->tr(L"已复制路径", L"Path copied")));
    } else if (cmd == L"reveal") {
      revealNavPathInExplorer(ctrl, p, is_dir);
    } else if (cmd == L"open") {
      ctrl->openExternalPath(p);
    }
  };
  el::ui::ContextMenu(cmp, std::move(child), std::move(mod));
}

// 渲染带大小写不敏感匹配高亮的文件名/路径行
void renderHighlightedText(std::wstring_view text,
                           std::wstring_view query,
                           const DshPalette& pal,
                           el::TokenId base_color_tok,
                           int base_weight) {
  if (query.empty()) {
    renderNavText(text, 13.f, base_color_tok, base_weight, el::Mod().growWeight(1.f));
    return;
  }
  auto it = std::search(text.begin(), text.end(), query.begin(), query.end(),
                        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  if (it == text.end()) {
    renderNavText(text, 13.f, base_color_tok, base_weight, el::Mod().growWeight(1.f));
    return;
  }
  const size_t pos = static_cast<size_t>(it - text.begin());
  const std::wstring_view pre = text.substr(0, pos);
  const std::wstring_view mid = text.substr(pos, query.size());
  const std::wstring_view suf = text.substr(pos + query.size());

  el::ui::Row(el::Mod().growWeight(1.f).alignItems(el::Align::Center).clipContent(), [&]() {
    if (!pre.empty()) renderNavText(pre, 13.f, base_color_tok, base_weight);
    el::ui::Box(
        el::Mod().padding(2.f, 0.f).radius(4.f).background(pal.accent.withAlpha(0.20f)),
        [&]() { renderNavText(mid, 13.f, el::Tk::kColorPrimary, 600); });
    if (!suf.empty()) renderNavText(suf, 13.f, base_color_tok, base_weight, el::Mod().growWeight(1.f));
  });
}

// 搜索过滤排除规则设置气泡（对齐原版 SearchSettingsPopover：.gitignore 开关 + 自定义规则增删启停）
void renderSearchRulesPopover(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal) {
  auto rule_draft = el::ui::UseState(std::wstring{});
  auto pop_open = el::ui::UseState(false);

  el::ui::PopoverProps pp;
  pp.placement = el::Placement::BelowEnd;
  pp.width = 264.f;
  pp.showArrow = false;
  pp.paddingX = 12.f;
  pp.paddingY = 10.f;
  pp.customBg = pal.bg_elevated;
  pp.onOpenChange = [pop_open](bool o) { pop_open.set(o); };

  el::ui::Popover(
      pp,
      [&]() {
        renderDshTooltip(
            ctrl->tr(L"搜索与过滤设置", L"Search & filter settings"),
            el::Placement::BelowEnd,
            [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod()
                      .fixedWidth(28.f)
                      .fixedHeight(28.f)
                      .alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center)
                      .cursorShape(el::CursorShape::Hand),
                  pop_open.get() ? pal.bg_hover : el::Color(0u), pal.bg_hover, 8.f,
                  el::Color(0u), 0.f, {},
                  [&]() {
                    renderDshIcon(DshIcon::SlidersFilter, 14.5f,
                                  pop_open.get() ? pal.accent : pal.text_secondary);
                  });
            },
            {}, 500, pop_open.get());
      },
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          renderNavText(ctrl->tr(L"文件过滤规则", L"File filter rules"),
                        12.5f, el::Tk::kColorTextPrimary, 600);

          // 遵守 .gitignore 开关行
          auto renderCheckRow = [&](bool checked, std::wstring_view label, std::function<void()> on_toggle) {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(28.f)
                    .padding(6.f, 0.f)
                    .gapSize(8.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 7.f, el::Color(0u), 0.f,
                onNavLeftDown(std::move(on_toggle)),
                [&]() {
                  el::ui::Box(
                      el::Mod()
                          .fixedWidth(15.f)
                          .fixedHeight(15.f)
                          .radius(4.f)
                          .background(checked ? pal.accent : el::Color(0u))
                          .border(checked ? pal.accent : pal.border_hairline, 1.f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center),
                      [&]() {
                        if (checked) renderDshIcon(DshIcon::CheckMark, 10.f, el::Color(0xFFFFFFFFu));
                      });
                  renderNavText(label, 12.f, el::Tk::kColorTextPrimary, 400, el::Mod().growWeight(1.f));
                });
          };

          renderCheckRow(
              ctrl->respectGitignore(),
              ctrl->tr(L"忽略常见构建/版本目录 (.gitignore)", L"Respect .gitignore defaults"),
              [ctrl]() { ctrl->setRespectGitignore(!ctrl->respectGitignore()); });

          renderCheckRow(
              ctrl->showHiddenFiles(),
              ctrl->tr(L"显示隐藏文件（以 . 开头）", L"Show hidden files (dotfiles)"),
              [ctrl]() { ctrl->toggleShowHiddenFiles(); });

          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

          renderNavText(ctrl->tr(L"自定义排除模式", L"Custom exclusion patterns"),
                        11.5f, el::Tk::kColorTextSecondary, 500);

          const auto& rules = ctrl->fileExclusionRules();
          if (rules.empty()) {
            renderNavText(ctrl->tr(L"暂无自定义规则", L"No custom rules"),
                          11.5f, el::Tk::kColorTextPlaceholder);
          } else {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
              for (size_t i = 0; i < rules.size(); ++i) {
                el::ui::Key(0xE1000000ULL + i, [&]() {
                  const auto& r = rules[i];
                  el::ui::Row(
                      el::Mod().fillMaxWidth().fixedHeight(26.f).gapSize(4.f).alignItems(el::Align::Center),
                      [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod()
                                .growWeight(1.f)
                                .fixedHeight(26.f)
                                .padding(6.f, 0.f)
                                .gapSize(8.f)
                                .alignItems(el::Align::Center)
                                .cursorShape(el::CursorShape::Hand),
                            el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                            onNavLeftDown([ctrl, i]() { ctrl->toggleFileExclusionRule(i); }),
                            [&]() {
                              el::ui::Box(
                                  el::Mod()
                                      .fixedWidth(14.f)
                                      .fixedHeight(14.f)
                                      .radius(4.f)
                                      .background(r.enabled ? pal.accent : el::Color(0u))
                                      .border(r.enabled ? pal.accent : pal.border_hairline, 1.f)
                                      .alignItems(el::Align::Center)
                                      .justifyContent(el::Justify::Center),
                                  [&]() {
                                    if (r.enabled) renderDshIcon(DshIcon::CheckMark, 9.f, el::Color(0xFFFFFFFFu));
                                  });
                              renderNavText(r.pattern, 12.f,
                                            r.enabled ? el::Tk::kColorTextPrimary : el::Tk::kColorTextPlaceholder,
                                            400, el::Mod().growWeight(1.f), true, el::Tk::kFontMono);
                            });

                        renderSmallIconBtn(
                            22.f,
                            [&]() { renderDshIcon(DshIcon::WinClose, 9.5f, pal.text_tertiary); },
                            [ctrl, i]() { ctrl->removeFileExclusionRule(i); }, false, 6.f);
                      });
                });
              }
            });
          }

          // 添加排除规则输入行
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            el::ui::InputProps ri;
            ri.value = rule_draft.get();
            ri.placeholder = ctrl->tr(L"如 *.log 或 target", L"e.g. *.log or target");
            ri.size = el::ControlSize::Sm;
            ri.onChange = [rule_draft](std::wstring v) { rule_draft.set(std::move(v)); };
            ri.onKeyDown = [ctrl, rule_draft](el::Event& ev) -> bool {
              if (ev.vk == el::Key::kEnter && !rule_draft.peek().empty()) {
                ctrl->addFileExclusionRule(rule_draft.peek());
                rule_draft.set(L"");
                return true;
              }
              return false;
            };
            el::ui::Input(ri, el::Mod().growWeight(1.f));

            renderSmallIconBtn(
                26.f,
                [&]() { renderDshIcon(DshIcon::PlusThin, 13.f, pal.text_secondary); },
                [ctrl, rule_draft]() {
                  if (!rule_draft.peek().empty()) {
                    ctrl->addFileExclusionRule(rule_draft.peek());
                    rule_draft.set(L"");
                  }
                },
                false, 7.f);
          });
        });
      });
}

}  // namespace

void renderFileTreeBody(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        el::dock::PaneId pane_id,
                        el::dock::TabId replace_tab,
                        std::function<void()> on_file_opened,
                        bool always_show_search) {
  // 对齐原版 FileNavigator.tsx：独立文件页按需展开搜索栏，预览伴随导航卡常显搜索栏
  const bool show_search_bar = always_show_search || ctrl->isFilesSearchOpen(pane_id);
  const std::wstring query = ctrl->fileTreeFilter(pane_id);

  // 搜索栏（支持 Esc 清空或收起、隐藏点文件开关、排除规则 Popover）
  if (show_search_bar) {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .padding(10.f, 8.f, 8.f, 4.f)
            .gapSize(4.f)
            .alignItems(el::Align::Center),
        [&]() {
          el::ui::InputProps fi;
          fi.value = query;
          fi.placeholder = ctrl->tr(L"搜索文件…", L"Search files…");
          fi.clearable = true;
          fi.autoFocus = !always_show_search;
          fi.size = el::ControlSize::Sm;
          fi.onChange = [ctrl, pane_id](std::wstring v) { ctrl->setFileTreeFilter(std::move(v), pane_id); };
          fi.onKeyDown = [ctrl, pane_id, always_show_search](el::Event& ev) -> bool {
            if (ev.vk == el::Key::kEscape) {
              if (always_show_search) {
                if (!ctrl->fileTreeFilter(pane_id).empty()) {
                  ctrl->setFileTreeFilter(L"", pane_id);
                } else {
                  ctrl->setPaneNavigatorOpen(pane_id, false);
                }
              } else {
                ctrl->setFilesSearchOpen(false, pane_id);
              }
              return true;
            }
            return false;
          };
          el::ui::Input(fi, el::Mod().growWeight(1.f));

          renderDshTooltip(
              ctrl->showHiddenFiles() ? ctrl->tr(L"隐藏点文件", L"Hide dotfiles")
                                      : ctrl->tr(L"显示隐藏文件", L"Show hidden files"),
              el::Placement::BelowEnd,
              [&]() {
                renderSmallIconBtn(
                    28.f,
                    [&]() {
                      renderDshIcon(ctrl->showHiddenFiles() ? DshIcon::Eye : DshIcon::EyeOff,
                                    14.5f, ctrl->showHiddenFiles() ? pal.accent : pal.text_secondary);
                    },
                    [ctrl]() { ctrl->toggleShowHiddenFiles(); },
                    ctrl->showHiddenFiles());
              },
              {}, 500);

          renderSearchRulesPopover(ctrl, pal);
        });
  }

  size_t match_count = 0;
  bool hidden_left_out = false;
  bool excluded_left_out = false;
  const std::vector<FileTreeRow> rows = ctrl->dockState().buildVisibleFileTreeRows(
      query, &match_count, &hidden_left_out, &excluded_left_out);

  // 搜索态结果计数与被过滤项提示条（对齐原版 FileTree 搜索反馈）
  if (!query.empty()) {
    el::ui::Row(
        el::Mod().fillMaxWidth().padding(12.f, 2.f, 10.f, 4.f).gapSize(6.f).alignItems(el::Align::Center),
        [&]() {
          const std::wstring summary =
              ctrl->isEnglish()
                  ? (std::to_wstring(match_count) + (match_count == 1 ? L" result" : L" results"))
                  : (L"找到 " + std::to_wstring(match_count) + L" 个匹配项");
          renderNavText(summary, 11.5f, el::Tk::kColorTextPlaceholder, 400, el::Mod().growWeight(1.f));

          if (hidden_left_out) {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                onNavLeftDown([ctrl]() { ctrl->toggleShowHiddenFiles(); }),
                [&]() {
                  renderNavText(ctrl->tr(L"包含隐藏文件", L"Include hidden"),
                                11.f, el::Tk::kColorPrimary, 500);
                });
          } else if (excluded_left_out) {
            renderNavText(ctrl->tr(L"已应用过滤规则", L"Filtered"), 11.f, el::Tk::kColorTextPlaceholder);
          }
        });
  }

  // 解析当前窗格激活的文件路径（用于高亮当前文件行）
  std::wstring active_file_path;
  if (auto dm = ctrl->dockModel()) {
    const el::dock::PaneId eff_pid = pane_id.valid() ? pane_id : dm->state().focusedPane;
    if (const auto* pane = dm->findPane(eff_pid); pane && pane->activeTab.valid()) {
      if (const auto* tab = dm->findTab(pane->activeTab); tab && tab->kind == L"file") {
        active_file_path = tab->contentId;
      }
    }
  }

  el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f).padding(6.f, 6.f), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(1.f), [&]() {
      if (rows.empty()) {
        el::ui::Box(el::Mod().fillMaxWidth().padding(14.f, 18.f), [&]() {
          renderNavText(query.empty() ? ctrl->tr(L"当前工作区暂无文件", L"No files in workspace")
                                      : ctrl->tr(L"未匹配到文件", L"No matching files"),
                        12.5f, el::Tk::kColorTextPlaceholder, 400, {}, false);
        });
        return;
      }

      const auto ssh_ws = exec::ssh::parseSshWorkspaceUri(ctrl->activeWorkspaceUtf8());
      const std::filesystem::path ws_local =
          ssh_ws ? std::filesystem::path{}
                 : std::filesystem::path(ctrl->activeWorkspacePath()).lexically_normal();
      std::wstring active_rel;
      if (!active_file_path.empty()) {
        if (ssh_ws) {
          const std::string fp_u8 = utf::wideToUtf8(active_file_path);
          std::string prefix = ssh_ws->remote_path;
          if (!prefix.ends_with('/')) prefix.push_back('/');
          if (fp_u8.starts_with(prefix)) active_rel = utf::utf8ToWide(fp_u8.substr(prefix.size()));
        } else {
          active_rel = std::filesystem::path(active_file_path)
                           .lexically_normal()
                           .lexically_relative(ws_local)
                           .generic_wstring();
        }
      }

      for (const auto& r : rows) {
        el::ui::Key(fnv1a64Nav(r.rel_path), [&]() {
          // 对齐原版 FileTree：层级缩进 22px，行圆角 12px，隐藏文件用 text_secondary 弱化显示
          const float left_pad = 10.f + static_cast<float>(r.depth) * 22.f;
          const bool is_current = (!r.is_dir && !active_rel.empty() && r.rel_path == active_rel);
          const bool is_dotfile = (!r.name.empty() && r.name.front() == L'.');
          const el::TokenId label_tok =
              is_dotfile ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPrimary;

          std::wstring full_path;
          if (ssh_ws) {
            std::wstring base = ctrl->activeWorkspacePath();
            if (!base.empty() && base.back() != L'/') base.push_back(L'/');
            full_path = base + r.rel_path;
          } else {
            full_path = (ws_local / r.rel_path).wstring();
          }

          renderNavPathContextMenu(
              ctrl, std::move(full_path), r.is_dir,
              [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fillMaxWidth()
                        .fixedHeight(30.f)
                        .padding(left_pad, 0.f, 10.f, 0.f)
                        .gapSize(8.f)
                        .alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    is_current ? pal.bg_active : el::Color(0u),
                    is_current ? pal.bg_active : pal.bg_hover,
                    12.f, el::Color(0u), 0.f,
                    onNavLeftDown([ctrl, is_dir = r.is_dir, rp = r.rel_path, pane_id, replace_tab,
                                   on_file_opened]() {
                      if (is_dir) {
                        ctrl->toggleDirExpanded(rp);
                      } else {
                        ctrl->openWorkspaceFileInDock(rp, 0, pane_id, replace_tab);
                        if (on_file_opened) on_file_opened();
                      }
                    }),
                    [&]() {
                      if (r.is_dir) {
                        renderDshIcon(r.expanded ? DshIcon::FolderOpen : DshIcon::FolderClosed,
                                      15.f, pal.text_tertiary);
                      } else {
                        renderFileTreeIcon(r.rel_path, 15.f);
                      }
                      renderHighlightedText(r.name, query, pal, label_tok, is_current ? 500 : 400);
                    });
              },
              el::Mod().fillMaxWidth());
        });
      }
    });
  });
}

// 三模式响应式浮动文件导航器（对齐原版 FileNavigator.tsx：push >=560px / overlay 400..560px / fill <400px 或窄窗）
void renderFilePreviewWithNavigator(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    el::dock::PaneId pane_id,
                                    el::dock::TabId current_tab_id,
                                    el::Slot preview_body) {
  auto host_ref = el::ui::UseMemo<std::shared_ptr<el::NodeRef>>(
      1u, []() { return std::make_shared<el::NodeRef>(); });

  const bool nav_open = ctrl->paneNavigatorOpen(pane_id);
  el::Rect host_rc{};
  const bool has_rc = host_ref->valid() && el::nodeRect(*host_ref, &host_rc);
  const float pane_w = (has_rc && host_rc.w > 10.f) ? host_rc.w : 600.f;
  const float win_w = el::currentWindow() ? el::currentWindow()->size().w : 1440.f;

  enum class NavMode : uint8_t { Push, Overlay, Fill };
  NavMode mode = NavMode::Push;
  if (win_w < 768.f || pane_w < 400.f) {
    mode = NavMode::Fill;
  } else if (pane_w < 560.f) {
    mode = NavMode::Overlay;
  }

  const float stored_w = ctrl->paneNavigatorWidth(pane_id);
  const float max_nav_w =
      (mode == NavMode::Push) ? std::max(180.f, pane_w - 336.f) : std::max(180.f, pane_w - 120.f);
  const float eff_nav_w = std::clamp(stored_w, 180.f, max_nav_w);

  auto renderNavCard = [&](bool dismiss_on_pick, bool resizable_left, float fixed_w) {
    struct NavCardBgVisual : el::VisualBase {
      el::Color bg;
      el::Color border;
      el::Color shadow;
    };
    auto vis = std::make_shared<NavCardBgVisual>();
    vis->bg = pal.bg_surface;
    vis->border = pal.border_card;
    vis->shadow = ctrl->isDarkTheme() ? el::Color(0x52000000u) : el::Color(0x1A000000u);

    el::EmitSpec card_spec;
    card_spec.kind = el::ComponentKind::Box;
    card_spec.layout = el::LayoutKind::Row;
    card_spec.visual = vis;
    card_spec.hitTestable = true;
    card_spec.draw = [](const void* vp, el::Canvas& cv) {
      const auto& v = *static_cast<const NavCardBgVisual*>(vp);
      cv.drawShadow(v.bounds, 16.f, 16.f, 0.f, 4.f, v.shadow);
      cv.fillRoundRect(v.bounds, 16.f, v.bg);
      cv.strokeRoundRect(v.bounds, 16.f, v.border, 0.5f);
    };

    el::Modifier host_mod = (fixed_w > 0.f)
                                ? el::Mod().fixedWidth(fixed_w).fillMaxHeight()
                                : el::Mod().fillMaxSize();
    el::ui::Stack(std::move(host_mod), [&]() {
      el::Emit(card_spec, el::Mod().fillMaxSize().radius(16.f).clipContent(), [&]() {
        el::ui::Column(el::Mod().growWeight(1.f).fillMaxHeight(), [&]() {
          // 对齐原版 FileNavigator.tsx：伴随预览打开时不重复渲染「文件」顶栏，由上方预览顶栏作为唯一标题栏，卡片内常显搜索栏与文件树
          renderFileTreeBody(
              ctrl, pal, pane_id, current_tab_id,
              dismiss_on_pick
                  ? std::function<void()>([ctrl, pane_id]() { ctrl->setPaneNavigatorOpen(pane_id, false); })
                  : std::function<void()>{},
              true);
        });
      });

      // 左边缘 10px 跨骑拖拽热区置于圆角裁剪卡片之外，避免左半边被 clipContent 裁掉、右半边被内容列吞掉
      if (resizable_left) {
        renderVerticalDragSplitter(
            pal, false, eff_nav_w, true,
            [ctrl, pane_id](float w) { ctrl->setPaneNavigatorWidth(pane_id, w); },
            false, 10.f, -5.f);
      }
    });
  };

  el::EmitSpec host_spec;
  host_spec.kind = el::ComponentKind::Box;
  host_spec.layout = el::LayoutKind::Stack;
  host_spec.hitTestable = true;
  *host_ref = el::Emit(host_spec, el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
    // 底层：Push 模式下右侧预留卡片占位，Overlay/Fill 模式下预览占满容器
    el::ui::Row(el::Mod().fillMaxSize().clipContent(), [&]() {
      el::ui::Box(el::Mod().growWeight(1.f).fillMaxHeight().clipContent(), std::move(preview_body));

      if (nav_open && mode == NavMode::Push) {
        el::ui::Box(
            el::Mod().fixedWidth(eff_nav_w + 16.f).fillMaxHeight().padding(8.f, 8.f, 8.f, 8.f),
            [&]() { renderNavCard(false, true, eff_nav_w); });
      }
    });

    // Overlay 模式：半透点击遮罩 + 右侧 8px 边距悬浮卡片
    if (nav_open && mode == NavMode::Overlay) {
      el::ui::Stack(
          el::Mod()
              .fillMaxSize()
              .background(ctrl->isDarkTheme() ? el::Color(0x38000000u) : el::Color(0x16000000u)),
          onNavLeftDown([ctrl, pane_id]() { ctrl->setPaneNavigatorOpen(pane_id, false); }),
          [&]() {
            el::ui::Row(
                el::Mod().fillMaxSize().padding(8.f).justifyContent(el::Justify::End),
                [&]() {
                  el::ui::Box(
                      el::Mod().fixedWidth(eff_nav_w).fillMaxHeight(),
                      [](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown) {
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() { renderNavCard(true, true, eff_nav_w); });
                });
          });
    }

    // Fill 模式（极窄窗格 <400px 或 <768px 视口）：齐边铺满当前窗格画布，选择文件后自动切回预览
    if (nav_open && mode == NavMode::Fill) {
      el::ui::Column(
          el::Mod().fillMaxSize().background(pal.bg_canvas),
          [&]() {
            renderFileTreeBody(
                ctrl, pal, pane_id, current_tab_id,
                [ctrl, pane_id]() { ctrl->setPaneNavigatorOpen(pane_id, false); },
                true);
          });
    }
  });
}

}  // namespace dsh::ui
