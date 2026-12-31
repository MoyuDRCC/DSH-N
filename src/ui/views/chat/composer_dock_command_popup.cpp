#include "ui/views/chat/composer_prompts_view.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/surface/slot_surface.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include "ui/views/chat/composer_dock_view_internal.h"

namespace dsh::ui {

namespace {

int popupFuzzyScore(std::wstring_view hay, std::wstring_view ndl) {
  if (ndl.empty()) return 100;
  auto eq = [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); };
  auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(), eq);
  if (it != hay.end()) {
    return (it == hay.begin()) ? 900 : 600;
  }
  size_t qi = 0;
  for (size_t hi = 0; hi < hay.size() && qi < ndl.size(); ++hi) {
    if (eq(hay[hi], ndl[qi])) ++qi;
  }
  return (qi == ndl.size()) ? 240 : -1;
}

}  // namespace

void renderComposerCommandPopup(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::NodeRef card_anchor,
                                std::function<void()> on_focus_composer,
                                std::string_view anchor_session_id,
                                bool anchor_is_main) {
  const uint64_t popup_key =
      anchor_is_main ? 0xD590u : (std::hash<std::string>{}(std::string(anchor_session_id)) ^ 0xD591u);
  el::ui::Key(popup_key, [&]() {
  const ComposerCommandPopup kind = ctrl->composerCommandPopup();
  const bool matches_anchor =
      (kind != ComposerCommandPopup::None) &&
      (anchor_is_main
           ? ctrl->isComposerCommandPopupMain()
           : (!ctrl->isComposerCommandPopupMain() && ctrl->composerCommandPopupTargetSid() == anchor_session_id));
  auto seen_kind = el::ui::UseState<int>(0);
  auto seen_switch = el::ui::UseState<uint64_t>(0u);
  auto query_st = el::ui::UseState<std::wstring>(std::wstring{});
  auto active_st = el::ui::UseState<int>(0);
  auto scroll_st = el::ui::UseState<float>(0.f);
  auto confirm_perm = el::ui::UseState<std::string>(std::string{});
  auto confirm_ack = el::ui::UseState<bool>(false);

  // 主区切换会话时自动关闭主区残留浮层（不影响 Dock 浮层）
  if (anchor_is_main && seen_switch.peek() != ctrl->sessionSwitchSeq()) {
    seen_switch.mutate() = ctrl->sessionSwitchSeq();
    if (matches_anchor) {
      ctrl->closeComposerCommandPopup(false);
      return;
    }
  }
  if (!matches_anchor) {
    if (seen_kind.peek() != 0) {
      seen_kind.mutate() = 0;
      query_st.mutate().clear();
      active_st.mutate() = 0;
      scroll_st.mutate() = 0.f;
      confirm_perm.mutate().clear();
      confirm_ack.mutate() = false;
    }
    return;
  }

  // 首次打开或切换浮层类型时先清空旧检索词，避免首帧被上一次筛选词污染
  const bool just_opened = (seen_kind.peek() != static_cast<int>(kind));
  if (just_opened) {
    seen_kind.mutate() = static_cast<int>(kind);
    query_st.mutate().clear();
    scroll_st.mutate() = 0.f;
    confirm_perm.mutate().clear();
    confirm_ack.mutate() = false;
  }

  struct PopupOption {
    std::string id;
    std::string provider_id;
    std::wstring group_label;
    std::wstring label;
    std::wstring badge;
    std::wstring detail;
    bool is_current = false;
    bool risky = false;
    bool needs_ack = false;
  };

  const std::string target_sid = anchor_is_main ? ctrl->activeSessionId() : std::string(anchor_session_id);
  const bool en = ctrl->isEnglish();
  const std::wstring q = query_st.get();
  std::vector<PopupOption> rows;
  if (kind == ComposerCommandPopup::Model) {
    const auto cur_sel = ctrl->modelSelectionForSession(target_sid);
    const std::string& cur_p = cur_sel.provider;
    const std::string& cur_m = cur_sel.model;
    for (const auto& g : ctrl->modelProviderGroups()) {
      // 区分账号登录渠道与官方 API 渠道，避免同显示名混成一组
      const std::wstring grp_lbl =
          (g.provider_id == "deepseek-account")
              ? std::wstring(ctrl->tr(L"DeepSeek 账号", L"DeepSeek Account"))
              : g.provider_name;
      for (const auto& m : g.models) {
        const std::wstring mid_w = utf::utf8ToWide(m.model_id);
        const int sc = std::max({popupFuzzyScore(m.display_name, q),
                                 popupFuzzyScore(mid_w, q),
                                 popupFuzzyScore(grp_lbl, q)});
        if (sc < 0) continue;
        PopupOption o;
        o.id = m.model_id;
        o.provider_id = m.provider_id;
        o.group_label = grp_lbl;
        o.label = m.display_name;
        o.badge = m.badge_text;
        if (mid_w != m.display_name) o.detail = mid_w;
        o.is_current = (m.provider_id == cur_p && m.model_id == cur_m);
        rows.push_back(std::move(o));
      }
    }
  } else if (kind == ComposerCommandPopup::Permission) {
    const bool auto_review_on = ctrl->pluginManager().isActive("auto-review");
    const std::string pmode = ctrl->permissionModeForSession(target_sid);
    struct PermDef {
      const char* id;
      const wchar_t* label_zh;
      const wchar_t* label_en;
      const wchar_t* detail_zh;
      const wchar_t* detail_en;
      const wchar_t* badge;
      bool risky;
      bool needs_ack;
    };
    static constexpr PermDef kPerms[] = {
        {"read-only", L"仅可查看", L"Read Only",
         L"只读访问工作区，禁止修改文件与执行写命令", L"Read-only workspace access; blocks edits and write commands",
         L"", false, false},
        {"workspace-write", L"工作区内修改", L"Workspace Write",
         L"允许在当前工作区内读写文件与运行命令", L"Read, edit files, and run commands inside workspace",
         L"", false, false},
        {"auto", L"自动", L"Auto",
         L"由审查模型按整条回复审查工具调用，拒绝则整批不执行", L"Reviews each response's tool calls together; a denial stops the whole response",
         L"EXP", false, true},
        {"danger-full-access", L"完全权限", L"Full access",
         L"关闭沙箱与审批门控，允许直接访问本机系统", L"Disables sandbox and approval gates across the system",
         L"", true, true},
    };
    for (const auto& pd : kPerms) {
      if (std::string_view(pd.id) == "auto" && !auto_review_on) continue;
      const std::wstring lbl = en ? pd.label_en : pd.label_zh;
      const std::wstring det = en ? pd.detail_en : pd.detail_zh;
      const std::wstring id_w = utf::utf8ToWide(pd.id);
      const int sc = std::max({popupFuzzyScore(lbl, q), popupFuzzyScore(det, q), popupFuzzyScore(id_w, q)});
      if (sc < 0) continue;
      rows.push_back({pd.id, {}, {}, lbl, pd.badge, det, pmode == pd.id, pd.risky, pd.needs_ack});
    }
  }

  // 计算每行 Y 坐标以支持分组头、首帧定位当前生效项及精准键盘滚动跟踪（34px 行高）
  constexpr float kRowH = 34.f;
  constexpr float kGroupH = 23.f;
  std::vector<float> row_tops(rows.size(), 0.f);
  float list_total_h = 0.f;
  auto isGroupStart = [&](size_t i) -> bool {
    if (rows[i].group_label.empty()) return false;
    if (i == 0) return true;
    return rows[i].provider_id != rows[i - 1].provider_id || rows[i].group_label != rows[i - 1].group_label;
  };
  for (size_t i = 0; i < rows.size(); ++i) {
    if (isGroupStart(i)) list_total_h += kGroupH;
    row_tops[i] = list_total_h;
    list_total_h += kRowH;
  }

  el::Rect anchor_rect{};
  const bool has_anchor = card_anchor.valid() && el::nodeRect(card_anchor, &anchor_rect);
  const float card_w = has_anchor ? std::max(260.f, anchor_rect.w) : 480.f;
  float max_card_h = 320.f;
  if (has_anchor) {
    const float avail = anchor_rect.y - 84.f - 4.f;
    if (avail > 120.f) max_card_h = std::min(max_card_h, avail);
  }
  const float search_h = 32.f;
  const float inner_w = std::max(120.f, card_w - 8.f);
  const float list_max_h = std::max(kRowH, max_card_h - search_h - 12.f);
  const float list_view_h = rows.empty() ? 32.f : std::min(list_max_h, std::max(kRowH, list_total_h));

  // 首次打开时将高亮停在当前生效项并自动滚入视口
  if (just_opened) {
    int cur_idx = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (rows[i].is_current) { cur_idx = static_cast<int>(i); break; }
    }
    active_st.mutate() = cur_idx;
    if (cur_idx >= 0 && cur_idx < static_cast<int>(row_tops.size())) {
      const float top = row_tops[static_cast<size_t>(cur_idx)];
      if (top + kRowH > list_view_h) {
        scroll_st.mutate() = std::clamp(top + kRowH - list_view_h, 0.f, std::max(0.f, list_total_h - list_view_h));
      }
    }
  }

  auto finishAndFocus = [ctrl, on_focus_composer](bool consume) {
    ctrl->closeComposerCommandPopup(consume);
    if (on_focus_composer) on_focus_composer();
  };

  // 危险权限二次确认弹窗（确认后应用并消费命令）
  if (!confirm_perm.get().empty()) {
    const std::string target_perm = confirm_perm.get();
    const bool is_full = (target_perm == "danger-full-access");
    el::ui::DialogProps dp;
    dp.width = 440.f;
    dp.title = is_full ? ctrl->tr(L"切换到完全权限", L"Switch to Full access")
                       : ctrl->tr(L"启用自动权限模式", L"Enable Auto permission mode");
    dp.onClose = [confirm_perm, confirm_ack]() mutable {
      confirm_perm.set({});
      confirm_ack.set(false);
    };
    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            renderDockLabel(
                is_full
                    ? ctrl->tr(L"完全权限会关闭沙箱隔离与命令审批，Agent 可直接读写工作区外文件并执行任意系统命令。",
                               L"Full access disables sandboxing and command approvals; the agent can access files and run commands across your system.")
                    : ctrl->tr(L"自动权限模式会在工具调用执行前，由审查模型按整条回复统一审查：任一调用被拒绝时，该回复的所有调用都不会执行；仅审查失败时会询问你一次。整条回复都是安全调用时默认跳过审查，可在插件设置中关闭。自动审查并非万无一失，仍可能漏掉危险操作。",
                               L"Auto permission mode reviews each response's tool calls together before they run: if it denies any call, none of the response's calls runs, and you are asked only once when the review fails. A response whose calls are all safe skips review by default; turn this off in the plugin settings. Automated review is not foolproof and can still miss unsafe actions."),
                13.f, el::Tk::kColorTextSecondary, 400, el::Tk::kFontBase, false, el::Mod().fillMaxWidth());
            el::ui::CheckboxProps cbp;
            cbp.checked = confirm_ack.get();
            cbp.label = ctrl->tr(L"我了解上述风险并确认切换", L"I understand the risks and want to proceed");
            cbp.onChange = [confirm_ack](bool v) mutable { confirm_ack.set(v); };
            el::ui::Checkbox(cbp);
          });
        },
        true,
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            el::ui::ButtonProps cancel_btn;
            cancel_btn.label = ctrl->tr(L"取消", L"Cancel");
            cancel_btn.size = el::ControlSize::Sm;
            cancel_btn.onClick = [confirm_perm, confirm_ack]() mutable {
              confirm_perm.set({});
              confirm_ack.set(false);
            };
            el::ui::Button(cancel_btn);
            el::ui::ButtonProps ok_btn;
            ok_btn.label = ctrl->tr(L"确认切换", L"Confirm");
            ok_btn.type = is_full ? el::ui::ButtonType::Danger : el::ui::ButtonType::Primary;
            ok_btn.size = el::ControlSize::Sm;
            ok_btn.disabled = !confirm_ack.get();
            ok_btn.onClick = [ctrl, target_sid, confirm_perm, confirm_ack, target_perm, finishAndFocus]() mutable {
              ctrl->setSandboxModeForSession(target_sid, target_perm, /*record_audit=*/true,
                                             "/permission " + target_perm);
              confirm_perm.set({});
              confirm_ack.set(false);
              finishAndFocus(true);
            };
            el::ui::Button(ok_btn);
          });
        });
    return;
  }

  auto applyIndex = [ctrl, target_sid, kind, rows, confirm_perm, confirm_ack, finishAndFocus](int idx) mutable {
    if (idx < 0 || idx >= static_cast<int>(rows.size())) return;
    const auto& opt = rows[static_cast<size_t>(idx)];
    if (kind == ComposerCommandPopup::Model) {
      ctrl->setModelSelectionForSession(target_sid, opt.provider_id, opt.id, {},
                                        /*preserve_effort_if_compatible=*/true);
      finishAndFocus(true);
    } else if (kind == ComposerCommandPopup::Permission) {
      if (opt.is_current) {
        finishAndFocus(true);
        return;
      }
      if (opt.needs_ack) {
        confirm_ack.set(false);
        confirm_perm.set(opt.id);
        return;
      }
      ctrl->setSandboxModeForSession(target_sid, opt.id, /*record_audit=*/true, "/permission " + opt.id);
      finishAndFocus(true);
    }
  };

  const int cur_active = rows.empty() ? -1 : std::clamp(active_st.get(), 0, static_cast<int>(rows.size()) - 1);
  const float cur_scroll = std::clamp(scroll_st.get(), 0.f, std::max(0.f, list_total_h - list_view_h));

  auto surf = makeMenuPopoverSurfaceVisual(pal, ctrl->isDarkTheme());

  el::EmitSpec panel_spec;
  panel_spec.kind = el::ComponentKind::Popover;
  panel_spec.layout = el::LayoutKind::Column;
  panel_spec.visual = surf;
  panel_spec.draw = drawMenuPopoverSurface;
  panel_spec.hitTestable = true;

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZDropdown)) + 1;
  os.anchor = has_anchor ? card_anchor.p : nullptr;
  os.placement = el::Placement::AboveStart;
  os.margin = 4.f;
  os.dismissOnOutsideClick = true;
  os.dismissIgnoreAnchor = false;
  os.onDismiss = [ctrl]() { ctrl->closeComposerCommandPopup(false); };

  el::EmitOverlay(os, panel_spec, el::Mod().fixedWidth(card_w).padding(4.f).gapSize(2.f), [&]() {
    // 顶部自动聚焦搜索输入行
    el::ui::Key(0xD59001u, [&]() {
      el::ui::InputProps si;
      si.value = q;
      si.placeholder = (kind == ComposerCommandPopup::Model)
                           ? ctrl->tr(L"搜索模型…", L"Search models…")
                           : ctrl->tr(L"搜索权限预设…", L"Search…");
      si.borderless = true;
      si.transparent = true;
      si.focusRing = false;
      si.autoFocus = true;
      si.minHeight = 28.f;
      si.padX = 7.f;
      si.onChange = [query_st, active_st, scroll_st](std::wstring v) mutable {
        query_st.set(std::move(v));
        active_st.set(0);
        scroll_st.set(0.f);
      };
      si.onKeyDown = [finishAndFocus, active_st, scroll_st, applyIndex, row_tops, list_total_h, list_view_h,
                      count = static_cast<int>(rows.size())](el::Event& ev) mutable -> bool {
        if (ev.type != el::EventType::KeyDown) return false;
        if (ev.vk == el::Key::kEscape || (ev.vk == el::Key::kTab && ev.shift)) {
          finishAndFocus(false);
          ev.stop();
          return true;
        }
        if ((ev.vk == el::Key::kDown || ev.vk == el::Key::kUp) && count > 0) {
          const int dir = (ev.vk == el::Key::kDown) ? 1 : -1;
          const int cur = std::clamp(active_st.peek(), 0, count - 1);
          const int next = (cur + dir + count) % count;
          active_st.set(next);
          const float top = row_tops[static_cast<size_t>(next)];
          float off = scroll_st.peek();
          if (top < off) off = top;
          else if (top + kRowH > off + list_view_h) off = top + kRowH - list_view_h;
          scroll_st.set(std::clamp(off, 0.f, std::max(0.f, list_total_h - list_view_h)));
          ev.stop();
          return true;
        }
        if ((ev.vk == el::Key::kEnter || (ev.vk == el::Key::kTab && !ev.shift)) && count > 0) {
          applyIndex(std::clamp(active_st.peek(), 0, count - 1));
          ev.stop();
          return true;
        }
        return false;
      };
      el::ui::Input(si, el::Mod().fillMaxWidth());
    });

    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));

    if (rows.empty()) {
      el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(32.f).padding(8.f, 0.f).alignItems(el::Align::Center), [&]() {
        renderDockLabel(ctrl->tr(L"没有匹配的选项", L"No matching options"),
                        12.f, el::Tk::kColorTextPlaceholder);
      });
      return;
    }

    el::ui::ScrollProps sp;
    sp.axis = el::Orientation::Vertical;
    sp.offset = cur_scroll;
    sp.contentExtent = list_total_h;
    sp.onScroll = [scroll_st](float v) mutable { scroll_st.set(v); };
    el::ui::Scroll(sp, el::Mod().fixedWidth(inner_w).fixedHeight(list_view_h), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        for (size_t i = 0; i < rows.size(); ++i) {
          const auto& opt = rows[i];
          if (isGroupStart(i)) {
            el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(kGroupH).padding(7.f, 4.f, 7.f, 2.f)
                            .alignItems(el::Align::Center),
                        [&]() {
                          renderDockLabel(opt.group_label, 11.f, el::Tk::kColorTextPlaceholder, 500);
                        });
          }
          const bool is_active = (static_cast<int>(i) == cur_active);
          const uint64_t row_key = std::hash<std::string>{}(opt.provider_id + ":" + opt.id) ^ 0xD59100ull;
          el::ui::Key(row_key, [&]() {
            el::ui::Row(
                el::Mod().fillMaxWidth().fixedHeight(kRowH).padding(8.f, 0.f).gapSize(6.f)
                    .radius(12.f).background(is_active ? pal.bg_hover : el::Color(0u))
                    .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                [active_st, applyIndex, idx = static_cast<int>(i)](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerMove) {
                    if (active_st.peek() != idx) active_st.set(idx);
                    return false;
                  }
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    applyIndex(idx);
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                  lf.size = 13.f;
                  lf.weight = 400;
                  lf.lineHeight = 20.f;
                  const float lw = std::min(220.f, std::ceil(el::shaper().measure(opt.label, lf, el::kInfinity, false).width) + 2.f);
                  el::ui::TextProps ltp{opt.label, el::Tk::kFontBase,
                                        opt.risky ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary};
                  ltp.fontSpec = &lf;
                  ltp.maxLines = 1;
                  ltp.ellipsis = true;
                  el::ui::Text(ltp, el::Mod().fixedWidth(lw));

                  if (!opt.badge.empty()) {
                    el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                    bf.size = 8.5f;
                    bf.weight = 500;
                    bf.lineHeight = 10.f;
                    const float bw = std::ceil(el::shaper().measure(opt.badge, bf, el::kInfinity, false).width) + 2.f;
                    el::ui::TextProps btp{opt.badge, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    btp.fontSpec = &bf;
                    el::ui::Text(btp, el::Mod().fixedWidth(bw));
                  }

                  if (!opt.detail.empty()) {
                    el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                    df.size = 12.f;
                    df.weight = 400;
                    df.lineHeight = 18.f;
                    el::ui::TextProps dtp{opt.detail, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    dtp.fontSpec = &df;
                    dtp.maxLines = 1;
                    dtp.ellipsis = true;
                    el::ui::Text(dtp, el::Mod().growWeight(1.f));
                  } else {
                    el::ui::Box(el::Mod().growWeight(1.f));
                  }

                  if (opt.is_current) {
                    renderDshIcon(DshIcon::CheckMark, 14.f, pal.text_primary);
                  }
                });
          });
        }
      });
    });
  });
  });
}

}  // namespace dsh::ui
