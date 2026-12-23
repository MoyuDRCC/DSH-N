#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/views/settings/chat_import_modal.h"

#include "base/utf.h"
#include "el/gfx/svg_doc.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/read_aloud_service.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/inspect/timeline_views.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <unordered_set>

#include "ui/plugin_ui/ui_plugin_slots_internal.h"

namespace dsh::ui {

// Welcome Hero 顶栏「工作树」新会话隔离胶囊：未入工作树时弹出基线分支与自定义命名浮层，已入时一键退出
void UiPluginHost::renderHeroWorktreeSlot(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  if (!mgr_ || !mgr_->isActive("forge") || !ctrl) return;
  const std::string ws = ctrl->activeWorkspaceUtf8();
  if (ws.empty() || ctrl->isActiveWorkspaceRemote() || ws.starts_with("ssh://")) return;
  auto wt_svc = mgr_->services().get<plugin::WorktreeService>();
  if (!wt_svc) return;

  el::ui::Key(fnv1a64("hero:worktree_toggle"), [&]() {
    struct BranchListState { bool loading = false; std::string error; std::vector<plugin::WorktreeBranchOption> items; };
    auto pop_open = el::ui::UseState(false);
    auto branches = el::ui::UseState(BranchListState{});
    auto selected_base = el::ui::UseState(std::string{});
    auto custom_name = el::ui::UseState(std::wstring{});
    auto seen_ws = el::ui::UseState(std::string{});
    if (seen_ws.peek() != ws) {
      seen_ws.mutate() = ws; pop_open.mutate() = false; branches.mutate() = BranchListState{};
      selected_base.mutate().clear(); custom_name.mutate().clear();
    }

    const auto wt_snap = wt_svc->snapshot();
    auto hero_it = wt_snap->by_session.find("__hero_new_session__");
    const bool svc_active = (hero_it != wt_snap->by_session.end() && hero_it->second.worktree_path == ws);
    const bool ctrl_active = ctrl->isHeroWorktreeEnabled();
    const bool active = ctrl_active || svc_active;
    const bool busy = ctrl->isHeroWorktreeBusy() || wt_snap->busy;
    const bool en = ctrl->isEnglish();
    const std::string branch = !ctrl->heroWorktreeBranch().empty()
                                   ? ctrl->heroWorktreeBranch()
                                   : (svc_active ? hero_it->second.branch : std::string{});
    const std::wstring label = busy ? std::wstring(trW(en, L"创建中…", L"Creating…"))
                                    : (active && !branch.empty() ? utf::utf8ToWide(branch) : std::wstring(trW(en, L"工作树", L"Worktree")));
    const std::wstring tip(active ? trW(en, L"已进入隔离工作树，点击返回主仓库", L"Isolated worktree active · click to return to main repo")
                                  : trW(en, L"选择基线分支并在独立 Git 工作树中开启新会话", L"Choose base branch & create an isolated Git worktree"));
    if (active && pop_open.peek()) pop_open.mutate() = false;

    auto renderTriggerBtn = [&](el::EventFn on_click) {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fixedHeight(28.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center)
              .cursorShape(busy ? el::CursorShape::Arrow : el::CursorShape::Hand),
          active ? pal.bg_preview_badge : el::Color(0u),
          active ? pal.bg_preview_badge.mix(pal.accent, 0.10f) : pal.bg_hover,
          8.f, el::Color(0u), 0.f, std::move(on_click), [&]() {
            renderDshIcon(DshIcon::GitFork, 14.5f, active ? pal.accent : pal.text_secondary);
            emitTxt(label, active && !branch.empty() ? el::Tk::kFontMono : el::Tk::kFontBase,
                    active ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary,
                    active && !branch.empty() ? 12.f : 13.f, 500, false, 1, el::Mod().maxSize(180.f, 20.f));
          });
    };

    if (active) {
      el::ui::Key(fnv1a64("hero:wt_active"), [&]() {
        const std::string fb_repo = svc_active ? hero_it->second.repo_root : std::string{};
        renderDshTooltip(tip, el::Placement::BelowCenter, [&]() {
          renderTriggerBtn([ctrl, wt_svc, busy, ctrl_active, fb_repo](el::Event& ev) {
            if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
            if (!busy) {
              if (ctrl_active) ctrl->toggleHeroWorktree();
              else {
                std::weak_ptr<AppController> wctrl = ctrl;
                wt_svc->exitWorktreeAsync("__hero_new_session__", [wctrl, fb_repo](Result<plugin::WorktreeBindingInfo> r) {
                  if (auto c = wctrl.lock()) static_cast<IUiHostBridge&>(*c).postUi([c, fb_repo, r = std::move(r)]() {
                    const std::string t = (r && !r.value().repo_root.empty()) ? r.value().repo_root : fb_repo;
                    if (!t.empty()) c->onWorktreeRootChanged(t);
                  });
                });
              }
            }
            ev.stop(); return true;
          });
        }, {}, 400);
      });
      return;
    }

    const bool is_open = pop_open.get();
    el::ui::PopoverProps pop;
    pop.open = &is_open; pop.placement = el::Placement::BelowStart; pop.width = 304.f;
    pop.showArrow = false; pop.autoClose = true; pop.menuSurface = true;
    pop.radius = 10.f; pop.paddingX = 12.f; pop.paddingY = 10.f;
    pop.onOpenChange = [pop_open](bool next) mutable { if (pop_open.valid()) pop_open.set(next); };

    auto openMenu = [ctrl, wt_svc, ws, pop_open, branches, selected_base, custom_name, seen_ws]() mutable {
      if (pop_open.peek()) { pop_open.set(false); return; }
      pop_open.set(true); custom_name.set(L""); branches.set(BranchListState{true, {}, {}});
      std::weak_ptr<AppController> wctrl = ctrl;
      wt_svc->listCandidateBranchesAsync(ws, [wctrl, branches, selected_base, seen_ws, req_ws = ws](
          Result<std::vector<plugin::WorktreeBranchOption>> res) mutable {
        if (auto c = wctrl.lock()) static_cast<IUiHostBridge&>(*c).postUi([branches, selected_base, seen_ws, req_ws, r = std::move(res)]() mutable {
          // 校验回调仍对应当前工作区，避免切换工作区后过期分支列表覆盖新状态
          if (!branches.valid() || !seen_ws.valid() || seen_ws.peek() != req_ws) return;
          if (!r) { branches.set(BranchListState{false, r.error().message, {}}); return; }
          BranchListState st{false, {}, std::move(r.value())};
          if (!st.items.empty() && selected_base.valid()) selected_base.set(st.items.front().name);
          branches.set(std::move(st));
        });
      });
    };

    auto submitCreate = [ctrl, pop_open, selected_base, custom_name]() mutable {
      std::string slug = utf::wideToUtf8(custom_name.peek());
      while (!slug.empty() && isAsciiSpace(slug.front())) slug.erase(slug.begin());
      while (!slug.empty() && isAsciiSpace(slug.back())) slug.pop_back();
      if (ctrl->worktreeUseBranchPrefix() && !slug.empty() && !slug.starts_with("dsh/")) slug = "dsh/" + slug;
      const std::string base = selected_base.peek();
      pop_open.set(false);
      ctrl->createHeroWorktreeWithOptionsAsync(base, slug);
    };

    el::ui::Key(fnv1a64("hero:wt_idle"), [&]() {
    el::ui::Popover(pop, [&]() {
      renderDshTooltip(tip, el::Placement::BelowCenter, [&]() {
        renderTriggerBtn([busy, openMenu](el::Event& ev) mutable {
          if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
          if (!busy) openMenu();
          ev.stop(); return true;
        });
      }, {}, 400);
    }, [&]() {
      const auto br_st = branches.get();
      const std::string cur_sel = selected_base.get();
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
        emitTxt(trW(en, L"新建隔离工作树", L"Create Isolated Worktree"), el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 600);
        emitTxt(trW(en, L"基线分支", L"Base branch"), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f, 500);
        // 分支列表的加载/报错/空态文本全部加 Key，与下方带 Key 的 Scroll 保持同等节点序，防止加载完成时重建 Input 丢焦点
        if (br_st.loading) {
          el::ui::Key(fnv1a64("hero_br:loading"), [&]() {
            emitTxt(trW(en, L"正在读取分支列表…", L"Loading branches…"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 12.f);
          });
        } else if (!br_st.error.empty()) {
          el::ui::Key(fnv1a64("hero_br:error"), [&]() {
            emitTxt(utf::utf8ToWide(br_st.error), el::Tk::kFontBase, el::Tk::kColorDanger, 11.5f);
          });
        } else if (br_st.items.empty()) {
          el::ui::Key(fnv1a64("hero_br:empty"), [&]() {
            emitTxt(trW(en, L"当前仓库暂无可选分支（将基于 HEAD 创建）", L"No branches found (defaults to HEAD)"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f);
          });
        } else {
          renderBoundedScrollContainer(144.f, true, pal.bg_subtle, 6.f, 4.f, 2.f, [&]() {
            size_t bi = 0;
            for (const auto& opt : br_st.items) {
              const bool sel = (cur_sel == opt.name);
              el::ui::Key(fnv1a64("hero_br:" + opt.name) ^ bi++, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().fixedHeight(26.f).padding(8.f, 0.f).gapSize(6.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    sel ? pal.bg_active : el::Color(0u), pal.bg_hover, 6.f,
                    sel ? pal.accent.withAlpha(0.45f) : el::Color(0u), sel ? 0.5f : 0.f,
                    onTap([selected_base, nm = opt.name]() mutable { selected_base.set(nm); }), [&]() {
                      std::wstring lbl = utf::utf8ToWide(opt.name);
                      if (opt.is_current) lbl += trW(en, L"（当前）", L" (current)");
                      emitTxt(lbl, el::Tk::kFontMono, sel ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary, 11.5f, sel ? 600 : 400, false, 1, el::Mod().growWeight(1.f));
                      if (opt.is_remote) emitTxt(trW(en, L"远程", L"remote"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 10.5f);
                    });
              });
            }
          });
        }
        emitTxt(trW(en, L"自定义分支名（可选）", L"Custom branch name (optional)"), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f, 500);
        el::ui::InputProps nin;
        nin.value = custom_name.get(); nin.size = el::ControlSize::Sm;
        nin.placeholder = trW(en, L"留空自动命名，如 feat/login", L"Leave blank to auto-name, e.g. feat/login");
        nin.onChange = [custom_name](std::wstring v) mutable { custom_name.set(std::move(v)); };
        nin.onSubmit = submitCreate;
        el::ui::Input(nin, el::Mod().fillMaxWidth());
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).justifyContent(el::Justify::End), [&]() {
          emitBtn(trW(en, L"取消", L"Cancel"), [pop_open]() mutable { pop_open.set(false); });
          emitBtn(trW(en, L"创建工作树", L"Create Worktree"), submitCreate, el::ui::ButtonType::Primary, busy || !br_st.error.empty());
        });
      });
    });
    });
  });
}

}  // namespace dsh::ui
