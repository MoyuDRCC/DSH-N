#include "ui/views/settings/settings_views.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "el/widgets/shortcut_recorder.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

// 渲染柔和阴影圆角模态表面（24px 弹窗圆角与层次阴影）
struct ModalPanelVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  float radius = 24.f;
  bool dark = false;
};

void drawModalPanelSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ModalPanelVisual*>(vp);
  const el::Color black(0xFF000000u);
  cv.drawShadow(v.bounds, v.radius, 26.f, 0.f, 8.f, black.withAlpha(v.dark ? 0.32f : 0.11f));
  cv.drawShadow(v.bounds, v.radius, 5.f, 0.f, 1.5f, black.withAlpha(v.dark ? 0.10f : 0.03f));
  cv.fillRoundRect(v.bounds, v.radius, v.bg);
  if (v.border.a() > 0) {
    cv.strokeRoundRect(v.bounds, v.radius, v.border, 0.5f);
  }
}

// 可编辑快捷键采用单枚 26px r10 胶囊包裹完整组合键，固定快捷键采用无底三级灰文本
void renderKeyCaps(const DshPalette& pal, const std::vector<std::wstring>& caps, bool boxed = true) {
  std::wstring joined;
  for (size_t i = 0; i < caps.size(); ++i) {
    const auto& cap = caps[i];
    if (cap == L" → " || cap == L" / ") {
      joined += cap;
    } else {
      if (!joined.empty() && !joined.ends_with(L" ") && !joined.ends_with(L"→ ")) {
        // 连续双击（如 Esc + Esc）按序列箭头展示，避免误解为同时按住
        joined += (i > 0 && caps[i - 1] == cap) ? L" → " : L" + ";
      }
      joined += cap;
    }
  }
  el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
  kf.size = 12.f;
  kf.weight = 400;
  if (!boxed) {
    el::ui::TextProps kp{joined, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
    kp.fontSpec = &kf;
    el::ui::Text(kp);
    return;
  }
  el::ui::Row(
      el::Mod()
          .fixedHeight(26.f)
          .padding(12.f, 0.f)
          .background(pal.bg_module_platform)
          .radius(10.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        el::ui::TextProps kp{joined, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        kp.fontSpec = &kf;
        el::ui::Text(kp);
      });
}

std::vector<std::wstring> splitFixedKeys(std::wstring_view raw) {
  std::vector<std::wstring> caps;
  size_t pos = 0;
  while (pos < raw.size()) {
    if (raw.substr(pos).starts_with(L" / ")) {
      caps.push_back(L" / ");
      pos += 3;
      continue;
    }
    const size_t plus = raw.find(L'+', pos);
    const size_t slash = raw.find(L" / ", pos);
    size_t next = std::min(plus, slash);
    const std::wstring_view tok = (next == std::wstring_view::npos) ? raw.substr(pos) : raw.substr(pos, next - pos);
    if (!tok.empty()) caps.emplace_back(tok);
    if (next == std::wstring_view::npos) break;
    pos = (next == plus) ? (plus + 1) : slash;
  }
  return caps;
}

std::wstring_view groupHeading(ShortcutGroup g, const std::shared_ptr<AppController>& ctrl) {
  switch (g) {
    case ShortcutGroup::Application: return L"";
    case ShortcutGroup::Input: return ctrl->tr(L"消息输入", L"Message input");
    case ShortcutGroup::Menus: return ctrl->tr(L"菜单与弹层", L"Menus and dialogs");
    case ShortcutGroup::Approval: return ctrl->tr(L"审批区域", L"Approval");
  }
  return L"";
}

// 校验快捷键是否与固定交互键或系统文本编辑保留键冲突
std::wstring validateReservedOrFixedChord(const std::shared_ptr<AppController>& ctrl,
                                          const el::KeyChord& chord) {
  const auto& k = chord.first;
  const bool has_mod = k.ctrl || k.alt;
  const bool is_fn = (k.vk >= el::Key::kF1 && k.vk <= el::Key::kF12);
  if (!has_mod && !is_fn) {
    return std::wstring(ctrl->tr(L"快捷键需要包含 Ctrl 或 Alt 修饰键（或使用功能键）",
                                 L"Shortcut must include Ctrl or Alt (or use a function key)"));
  }
  if (k.ctrl && !k.alt && !k.shift) {
    if (k.vk == el::Key::kEnter) {
      return std::wstring(ctrl->tr(L"已被固定快捷键「互补发送」占用",
                                   L"Reserved for fixed shortcut “Complementary send”"));
    }
    if (k.vk == el::Key::kC || k.vk == el::Key::kV || k.vk == el::Key::kX ||
        k.vk == el::Key::kA || k.vk == el::Key::kZ || k.vk == el::Key::kY) {
      return std::wstring(ctrl->tr(L"该组合为系统文本编辑保留快捷键，不可覆盖",
                                   L"Reserved for standard text editing"));
    }
  }
  return {};
}

// 支持空格分隔的多词搜索匹配（例如 "dock 终端" 或 "ctrl b"）
bool matchesShortcutQuery(std::wstring_view label,
                          std::wstring_view key_text,
                          std::wstring_view query) {
  if (query.empty()) return true;
  size_t pos = 0;
  while (pos < query.size()) {
    while (pos < query.size() && query[pos] == L' ') ++pos;
    if (pos >= query.size()) break;
    size_t end = query.find(L' ', pos);
    if (end == std::wstring_view::npos) end = query.size();
    const std::wstring_view tok = query.substr(pos, end - pos);
    if (!containsInsensitiveW(label, tok) && !containsInsensitiveW(key_text, tok)) {
      return false;
    }
    pos = end;
  }
  return true;
}

std::string_view normalizeShortcutCommandId(std::string_view id) {
  return id == "fontSize.increase.shift" ? std::string_view("fontSize.increase") : id;
}

std::wstring findCommandLabel(const std::shared_ptr<AppController>& ctrl, std::string_view id) {
  const std::string_view norm = normalizeShortcutCommandId(id);
  for (const auto& e : shortcutCatalog()) {
    if (norm == e.id) return std::wstring(ctrl->tr(e.label_zh, e.label_en));
  }
  return utf::utf8ToWide(norm);
}

}  // namespace

void renderShortcutsModal(const std::shared_ptr<AppController>& ctrl) {
  if (!ctrl->isShortcutsModalOpen()) {
    if (ctrl->isShortcutRecording()) ctrl->setShortcutRecording(false);
    return;
  }

  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  auto query_st = el::ui::UseState(std::wstring{});
  auto editing_id = el::ui::UseState(std::string{});
  auto conflict_text = el::ui::UseState(std::wstring{});
  auto confirm_reset_all = el::ui::UseState(false);

  // 同步当前是否处于快捷键录制编辑态，防止录制期间 Ctrl+/ 误关闭弹窗
  ctrl->setShortcutRecording(!editing_id.peek().empty());

  el::Size win = el::currentWindow() ? el::currentWindow()->size() : el::Size{1440.f, 900.f};
  if (win.w < 100.f || win.h < 100.f) win = {1440.f, 900.f};
  const float panel_w = std::min(480.f, std::max(320.f, win.w - 48.f));
  const float panel_h = std::min(600.f, std::max(360.f, win.h - 108.f));

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZDialog)) + 20;
  os.placement = el::Placement::Center;
  os.modal = true;
  os.margin = 0.f;
  os.dismissOnOutsideClick = false;
  os.onDismiss = [ctrl, editing_id, confirm_reset_all]() mutable {
    if (confirm_reset_all.peek()) {
      confirm_reset_all.set(false);
    } else if (!editing_id.peek().empty()) {
      editing_id.set("");
      ctrl->setShortcutRecording(false);
    } else {
      ctrl->setShortcutRecording(false);
      ctrl->setShortcutsModalOpen(false);
    }
  };

  el::EmitSpec root;
  root.kind = el::ComponentKind::Dialog;
  root.layout = el::LayoutKind::Stack;
  root.hitTestable = true;

  el::EmitOverlay(
      os, root,
      el::Mod()
          .fixedWidth(win.w)
          .fixedHeight(win.h)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        // 半透明遮罩
        const el::Color mask_col = ctrl->isDarkTheme() ? el::Color(0x80000000u) : el::Color(0x3D000000u);
        el::EmitSpec scrim;
        scrim.kind = el::ComponentKind::Dialog;
        scrim.hitTestable = true;
        scrim.onEvent = [ctrl, editing_id, confirm_reset_all](el::Event& ev) mutable {
          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            editing_id.set("");
            confirm_reset_all.set(false);
            ctrl->setShortcutsModalOpen(false);
            ev.stop();
            return true;
          }
          return false;
        };
        el::Emit(scrim, el::Mod().fixedWidth(win.w).fixedHeight(win.h).background(mask_col));

        // 480×600 圆角 24px 居中面板
        auto panel_vis = std::make_shared<ModalPanelVisual>();
        panel_vis->bg = pal.bg_elevated;
        panel_vis->border = pal.border_l1;
        panel_vis->radius = 24.f;
        panel_vis->dark = ctrl->isDarkTheme();

        el::EmitSpec panel;
        panel.kind = el::ComponentKind::Dialog;
        panel.layout = el::LayoutKind::Column;
        panel.visual = panel_vis;
        panel.draw = drawModalPanelSurface;
        panel.hitTestable = true;
        panel.onEvent = [](el::Event& ev) {
          if (ev.type == el::EventType::PointerDown) {
            ev.stop();
            return true;
          }
          return false;
        };

        el::Emit(panel, el::Mod().fixedWidth(panel_w).fixedHeight(panel_h).clipContent(), [&]() {
          // 顶部标题行
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(56.f)
                  .padding(24.f, 18.f, 14.f, 8.f)
                  .alignItems(el::Align::Center),
              [&]() {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 16.f;
                tf.weight = 500;
                tf.lineHeight = 24.f;
                el::ui::TextProps tp{ctrl->tr(L"快捷键", L"Keyboard shortcuts"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                el::ui::Text(tp, el::Mod().growWeight(1.f));

                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fixedWidth(28.f)
                        .fixedHeight(28.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([ctrl, editing_id]() mutable {
                      editing_id.set("");
                      ctrl->setShortcutsModalOpen(false);
                    }),
                    [&]() { renderVecIcon(L"close", 14.f, pal.text_primary); });
              });

          // 搜索框（36px 高度、搜索图标与打开即自动聚焦）
          el::ui::Row(
              el::Mod().fillMaxWidth().padding(24.f, 4.f, 24.f, 12.f).gapSize(8.f).alignItems(el::Align::Center),
              [&]() {
                el::ui::InputProps si;
                si.value = query_st.get();
                si.placeholder = ctrl->tr(L"搜索快捷键", L"Search shortcuts");
                si.prefixIcon = L"search";
                si.clearable = true;
                si.autoFocus = true;
                si.size = el::ControlSize::Md;
                si.onChange = [ctrl, query_st, editing_id, conflict_text](std::wstring v) mutable {
                  query_st.set(std::move(v));
                  if (!editing_id.peek().empty()) {
                    editing_id.set("");
                    conflict_text.set(L"");
                    ctrl->setShortcutRecording(false);
                  }
                };
                el::ui::Input(si, el::Mod().fillMaxWidth());
              });

          // 分组快捷键滚动列表
          const std::wstring q = query_st.get();
          const auto& cfg = ctrl->config();
          const std::string cur_edit = editing_id.get();
          size_t matched_total = 0;

          const bool sidechat_on = ctrl->isSidechatEnabled();
          const size_t customized = countCustomizedShortcuts(cfg, sidechat_on);
          constexpr float kFooterH = 54.f;
          const float list_h = std::max(180.f, panel_h - 56.f - 52.f - kFooterH);
          el::ui::ScrollProps list_sp;
          list_sp.gutter = el::ScrollbarGutter::Stable;
          el::ui::Scroll(list_sp, el::Mod().fixedWidth(panel_w).fixedHeight(list_h).clipContent(), [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().padding(24.f, 0.f, 15.f, 16.f).gapSize(14.f), [&]() {
              static constexpr ShortcutGroup kGroups[] = {
                  ShortcutGroup::Application,
                  ShortcutGroup::Input,
                  ShortcutGroup::Menus,
                  ShortcutGroup::Approval,
              };
              for (ShortcutGroup grp : kGroups) {
                std::vector<const ShortcutCatalogEntry*> items;
                for (const auto& entry : shortcutCatalog()) {
                  if (entry.group != grp) continue;
                  if (!sidechat_on && std::string_view(entry.id) == "session.sideChat") continue;
                  const std::wstring_view label = ctrl->tr(entry.label_zh, entry.label_en);
                  std::wstring key_text;
                  if (entry.editable) {
                    const el::KeyChord ch = resolveShortcutChord(cfg, entry.id);
                    key_text = ch.valid() ? el::ShortcutManager::formatChord(ch) : L"";
                  } else {
                    key_text = std::wstring(ctrl->tr(entry.fixed_keys_zh, entry.fixed_keys_en));
                  }
                  if (!matchesShortcutQuery(label, key_text, q)) {
                    continue;
                  }
                  items.push_back(&entry);
                }
                if (items.empty()) continue;
                matched_total += items.size();

                el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                  const std::wstring_view heading = groupHeading(grp, ctrl);
                  if (!heading.empty()) {
                    el::FontSpec gf = el::Tok::font(el::Tk::kFontBase);
                    gf.size = 12.f;
                    gf.weight = 500;
                    gf.lineHeight = 18.f;
                    el::ui::TextProps gp{heading, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    gp.fontSpec = &gf;
                    el::ui::Text(gp, el::Mod().padding(0.f, 4.f, 0.f, 4.f));
                  }

                  for (const ShortcutCatalogEntry* entry : items) {
                    el::ui::Key(std::hash<std::string_view>{}(entry->id), [&]() {
                    const bool is_editing = entry->editable && (cur_edit == entry->id);
                    const bool is_modified =
                        entry->editable && (cfg.custom_shortcuts.find(entry->id) != cfg.custom_shortcuts.end());
                    const el::KeyChord cur_chord =
                        entry->editable ? resolveShortcutChord(cfg, entry->id) : el::KeyChord{};

                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod()
                              .fillMaxWidth()
                              .minSize(0.f, 42.f)
                              .padding(8.f, 4.f)
                              .gapSize(8.f)
                              .alignItems(el::Align::Center)
                              .cursorShape(entry->editable ? el::CursorShape::Hand : el::CursorShape::Arrow),
                          is_editing ? pal.bg_subtle : el::Color(0u),
                          entry->editable ? pal.bg_hover : el::Color(0u),
                          12.f, el::Color(0u), 0.f,
                          entry->editable
                              ? el::ui::makeActivatableHandler(
                                    [ctrl, id = std::string(entry->id), editing_id, conflict_text]() mutable {
                                      conflict_text.set(L"");
                                      const std::string next_id = (editing_id.peek() == id) ? "" : id;
                                      editing_id.set(next_id);
                                      ctrl->setShortcutRecording(!next_id.empty());
                                    })
                              : el::EventFn{},
                          [&]() {
                            el::ui::Row(el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
                              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                              lf.size = 13.5f;
                              lf.weight = 400;
                              el::ui::TextProps lp{ctrl->tr(entry->label_zh, entry->label_en),
                                                   el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                              lp.fontSpec = &lf;
                              el::ui::Text(lp);

                              if (is_modified) {
                                el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                                mf.size = 11.f;
                                el::ui::TextProps mp{ctrl->tr(L"已修改", L"Modified"),
                                                     el::Tk::kFontBase, el::Tk::kColorPrimary};
                                mp.fontSpec = &mf;
                                el::ui::Text(mp);
                              }
                            });

                            if (entry->editable) {
                              if (cur_chord.valid()) {
                                renderKeyCaps(pal, splitShortcutKeyCaps(cur_chord), true);
                              } else {
                                el::ui::Row(
                                    el::Mod().fixedHeight(26.f).padding(12.f, 0.f).background(pal.bg_module_platform)
                                        .radius(10.f).alignItems(el::Align::Center),
                                    [&]() {
                                      el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                                      uf.size = 12.f;
                                      el::ui::TextProps up{ctrl->tr(L"暂无快捷键", L"No shortcut"),
                                                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                      up.fontSpec = &uf;
                                      el::ui::Text(up);
                                    });
                              }
                            } else {
                              renderKeyCaps(
                                  pal, splitFixedKeys(ctrl->tr(entry->fixed_keys_zh, entry->fixed_keys_en)), false);
                            }
                          },
                          entry->editable ? pal.bg_active : el::Color(0u),
                          entry->editable,
                          !entry->editable);

                      // 内联录制编辑面板（独立 Key 隔离，单键组合无需 750ms 二段和弦等待）
                      el::ui::Key(0x65646974ULL, [&]() {
                      if (is_editing) {
                        el::ui::Column(
                            el::Mod()
                                .fillMaxWidth()
                                .background(pal.bg_surface)
                                .border(pal.border_hairline, 0.5f)
                                .radius(12.f)
                                .padding(10.f, 8.f)
                                .gapSize(8.f),
                            [&]() {
                              el::ui::KeybindingRecorderProps rec;
                              rec.value = cur_chord;
                              rec.placeholder = ctrl->tr(L"点击后按下新快捷键…", L"Click and press new shortcut…");
                              rec.recordingText = ctrl->tr(L"请按下快捷键（Esc 取消）…", L"Press shortcut (Esc to cancel)…");
                              rec.allowChord = false;
                              rec.clearable = true;
                              rec.conflictText = conflict_text.get();
                              rec.onChange = [ctrl, id = std::string(entry->id), conflict_text](el::KeyChord next) mutable {
                                if (next.valid()) {
                                  if (const std::wstring reserved_err = validateReservedOrFixedChord(ctrl, next);
                                      !reserved_err.empty()) {
                                    conflict_text.set(reserved_err);
                                    return;
                                  }
                                  if (auto* sm = el::shortcutsOrNull()) {
                                    const auto conflicts = sm->findConflicts(next, id);
                                    for (const auto& cid : conflicts) {
                                      const std::string_view norm = normalizeShortcutCommandId(cid);
                                      if (norm == id) continue;
                                      const std::wstring names = findCommandLabel(ctrl, norm);
                                      conflict_text.set(
                                          std::wstring(ctrl->tr(L"已被「", L"Already used by “")) + names +
                                          std::wstring(ctrl->tr(L"」占用", L"”")));
                                      return;
                                    }
                                  }
                                }
                                conflict_text.set(L"");
                                ctrl->setCustomShortcut(id, next);
                                ctrl->showSidebarToast(
                                    std::wstring(ctrl->tr(L"快捷键已更新", L"Shortcut updated")),
                                    ToastTone::Success);
                              };
                              el::ui::KeybindingRecorder(rec, el::Mod().fillMaxWidth());

                              el::ui::Row(
                                  el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center),
                                  [&]() {
                                    el::ui::Box(el::Mod().growWeight(1.f));
                                    if (is_modified) {
                                      el::ui::ButtonProps rb;
                                      rb.label = ctrl->tr(L"恢复默认", L"Restore default");
                                      rb.type = el::ui::ButtonType::Text;
                                      rb.size = el::ControlSize::Sm;
                                      rb.onClick = [ctrl, id = std::string(entry->id), conflict_text]() mutable {
                                        conflict_text.set(L"");
                                        ctrl->resetCustomShortcut(id);
                                      };
                                      el::ui::Button(rb);
                                    }
                                    el::ui::ButtonProps done_btn;
                                    done_btn.label = ctrl->tr(L"完成", L"Done");
                                    done_btn.type = el::ui::ButtonType::Primary;
                                    done_btn.size = el::ControlSize::Sm;
                                    done_btn.onClick = [ctrl, editing_id, conflict_text]() mutable {
                                      conflict_text.set(L"");
                                      editing_id.set("");
                                      ctrl->setShortcutRecording(false);
                                    };
                                    el::ui::Button(done_btn);
                                  });
                            });
                      }
                      });
                    });
                    });
                  }
                });
              }

              if (matched_total == 0) {
                el::ui::EmptyProps emp;
                emp.description = ctrl->tr(L"没有匹配的快捷键", L"No matching shortcuts");
                el::ui::Empty(emp, el::Mod().fillMaxWidth().padding(0.f, 40.f));
              }
            });
          });

          // 底部固定恢复全部默认栏（左侧恢复全部默认按钮，右侧已自定义计数）
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(kFooterH)
                  .padding(24.f, 0.f)
                  .gapSize(10.f)
                  .alignItems(el::Align::Center),
              [&]() {
                el::ui::Key(confirm_reset_all.get() ? 0x72737431ULL : 0x72737430ULL, [&]() {
                if (confirm_reset_all.get()) {
                  el::ui::ButtonProps ok_btn;
                  ok_btn.label = ctrl->tr(L"确认恢复", L"Restore all");
                  ok_btn.type = el::ui::ButtonType::Danger;
                  ok_btn.size = el::ControlSize::Sm;
                  ok_btn.onClick = [ctrl, confirm_reset_all, editing_id, conflict_text]() mutable {
                    confirm_reset_all.set(false);
                    editing_id.set("");
                    conflict_text.set(L"");
                    ctrl->resetAllCustomShortcuts();
                    ctrl->showSidebarToast(
                        std::wstring(ctrl->tr(L"已恢复全部默认快捷键", L"All shortcuts restored to defaults")),
                        ToastTone::Success);
                  };
                  el::ui::Button(ok_btn);

                  el::ui::ButtonProps c_btn;
                  c_btn.label = ctrl->tr(L"取消", L"Cancel");
                  c_btn.size = el::ControlSize::Sm;
                  c_btn.onClick = [confirm_reset_all]() mutable { confirm_reset_all.set(false); };
                  el::ui::Button(c_btn);
                } else {
                  el::ui::ButtonProps r_btn;
                  r_btn.label = ctrl->tr(L"恢复全部默认", L"Reset all");
                  r_btn.size = el::ControlSize::Sm;
                  r_btn.disabled = (customized == 0);
                  r_btn.onClick = [confirm_reset_all]() mutable { confirm_reset_all.set(true); };
                  el::ui::Button(r_btn);
                }
                });

                el::ui::Box(el::Mod().growWeight(1.f));

                std::wstring count_w;
                if (customized > 0) {
                  count_w = std::wstring(ctrl->tr(L"{count} 项已自定义", L"{count} customized"));
                  const std::wstring count_s = std::to_wstring(customized);
                  if (const size_t pos = count_w.find(L"{count}"); pos != std::wstring::npos) {
                    count_w.replace(pos, 7, count_s);
                  }
                } else {
                  count_w = std::wstring(ctrl->tr(L"当前均为默认快捷键", L"All shortcuts are default"));
                }
                el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                cf.size = 12.5f;
                el::ui::TextProps cp{count_w, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                cp.fontSpec = &cf;
                el::ui::Text(cp);
              });
        });
      });
}

}  // namespace dsh::ui
