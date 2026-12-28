#include "ui/views/shell/sidebar_internal.h"

#include "base/utf.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/model/sidebar_search_index.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

// 渲染顶部「工作区 / 会话」标题行 + 180ms 联动搜索胶囊 + 定位当前会话 + 3 组视图选项 + 添加工作区下拉
void renderWorkspaceSectionHeader(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  const std::shared_ptr<HoverCardGroupState>& hc_group,
                                  const SidebarFrameCtx& frame_ctx) {
  auto search_anim = el::ui::UseMemo<std::shared_ptr<LocalSmoothTransition>>(
      1u, []() { return std::make_shared<LocalSmoothTransition>(); });
  auto search_tick = el::ui::UseState<uint64_t>(0u);
  auto view_menu_open = el::ui::UseState(false);
  auto add_menu_open = el::ui::UseState(false);
  if (view_menu_open.peek()) hc_group->keepMenuAlive("hdr-view");
  if (add_menu_open.peek()) hc_group->keepMenuAlive("hdr-add");

  // 局部 Scope + 60fps 局部 tick 驱动 180ms 搜索条展开/收缩过渡，不触发全局 requestCompose
  el::ui::Scope([&]() {
    (void)search_tick.get();
    const float search_t =
        stepLocalSmoothTransition(search_anim, ctrl->isSidebarSearchOpen() ? 1.f : 0.f, 180.0, search_tick);
    const float chrome_op = std::clamp(1.f - search_t / 0.67f, 0.f, 1.f);
    const float bar_op = std::clamp((search_t - 0.15f) / 0.85f, 0.f, 1.f);

    const std::string& active_plugin_mode = frame_ctx.active_plugin_mode_id;
    const bool is_flat = active_plugin_mode.empty() && (ctrl->sessionGroupMode() == SessionGroupMode::Flat);
    const auto& plugin_group_modes = frame_ctx.groupModes();
    const plugin::SidebarGroupModeSnapshot* active_mode_snap = nullptr;
    for (const auto& m : plugin_group_modes) {
      if (m.full_mode_id == active_plugin_mode) {
        active_mode_snap = &m;
        break;
      }
    }
    const std::string active_drill_id =
        active_mode_snap ? ctrl->sidebarGroupDrillId(active_plugin_mode) : std::string{};
    PluginMenuEvalCtx hdr_eval_ctx;
    hdr_eval_ctx.has_groups = active_mode_snap ? !active_mode_snap->groups.empty()
                                               : frame_ctx.hasAnyGroups();
    hdr_eval_ctx.in_group_mode = (active_mode_snap != nullptr);
    hdr_eval_ctx.in_drill_mode = active_mode_snap && ctrl->sidebarGroupView() == "drill" &&
                                 active_mode_snap->supports_drill && !active_drill_id.empty();

  const std::wstring search_sc = formatShortcutDisplay(ctrl->config(), "sidebar.search");
  const std::wstring locate_sc = formatShortcutDisplay(ctrl->config(), "sidebar.locateSession");
  const std::wstring add_ws_sc = formatShortcutDisplay(ctrl->config(), "workspace.add");
  // 静态标题左距 12px（与导航行文字垂直对齐），展开搜索框左距收缩至 4px（与「新会话」按钮左缘对齐）
  const float pad_l = (kSidebarRowInsetX + kSidebarRowPadL) - 8.f * search_t;
  const float pad_r = 3.f + 1.f * search_t;
  const float hdr_gap = 4.f * (1.f - search_t);
  const auto& ws_hdr_actions = frame_ctx.workspaceHeaderActions();
  // 按侧栏可用宽度限制行内插件动作数量（预留至少 ~85px 标题空间，超出的项收纳至添加菜单防止区头裁切）
  const size_t max_inline_ws_hdr = std::min<size_t>(
      ws_hdr_actions.size(),
      std::clamp<size_t>(static_cast<size_t>(std::max(0.f, (ctrl->sidebarWidth() - 220.f) / 32.f)), 1u, 3u));
  const float extra_hdr_w = static_cast<float>(max_inline_ws_hdr) * 32.f;

  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(36.f)
          .padding(pad_l, 0.f, pad_r, 0.f)
          .alignItems(el::Align::Center)
          .gapSize(hdr_gap)
          .clipContent(),
      [&]() {
        // 1) 左侧标题：随 search_t 平滑收缩、左移 4px 并在前 120ms 淡出（扣除插件动作按钮宽度防止动画溢出）
        if (search_t < 0.99f) {
          el::Modifier lbl_mod = el::Mod().alignItems(el::Align::Center).clipContent();
          if (search_t <= 0.01f) {
            lbl_mod.growWeight(1.f);
          } else {
            const float rest_w = std::max(0.f, (ctrl->sidebarWidth() - 152.f - extra_hdr_w) * (1.f - search_t));
            lbl_mod.fixedWidth(rest_w).opacity(chrome_op).translate(-4.f * search_t, 0.f);
          }
          el::ui::Row(std::move(lbl_mod), [&]() {
            el::FontSpec wf = el::Tok::font(el::Tk::kFontBase);
            wf.size = 14.f;
            el::ui::TextProps wp{
                is_flat ? ctrl->tr(L"会话", L"Sessions") : ctrl->tr(L"工作区", L"Workspaces"),
                el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            wp.fontSpec = &wf;
            wp.wrap = false;
            wp.maxLines = 1;
            wp.ellipsis = true;
            el::ui::Text(wp, el::Mod().growWeight(1.f));
          });
        }

        // 2) 中间搜索控件（静态按钮与展开胶囊各自独立 Key 隔离，防止过渡阈值切换触发右侧按钮组 Hook 槽位漂移）
        if (search_t <= 0.01f) {
          el::ui::Key(0x4844525331ULL, [&]() {
            renderDshTooltip(
                ctrl->tr(L"搜索会话", L"Search sessions"),
                el::Placement::BelowCenter,
                [&]() {
                  renderSmallIconBtn(
                      28.f,
                      [&]() { renderVecIcon(L"search", 14.f, pal.text_secondary); },
                      [ctrl]() { ctrl->setSidebarSearchOpen(true); });
                },
                search_sc);
          });
        } else {
          el::ui::Key(0x4844525332ULL, [&]() {
            const float search_h = std::round(28.f + 4.f * search_t);
            const float border_alpha =
                (static_cast<float>(pal.border_l4.a()) / 255.f) * search_t;
            const float icon_sz = 14.f - 2.5f * search_t;
            el::ui::Row(
                el::Mod()
                    .growWeight(1.f)
                    .fixedHeight(search_h)
                    .background(el::Color(0u))
                    .border(pal.border_l4.withAlpha(border_alpha), 0.5f)
                    .radius(8.f + 4.f * search_t)
                    .padding(8.f, 0.f, 4.f, 0.f)
                    .gapSize(4.f)
                    .alignItems(el::Align::Center)
                    .clipContent(),
                [&]() {
                  renderVecIcon(L"search", icon_sz, pal.text_tertiary);
                  if (search_t > 0.25f) {
                    el::ui::Row(
                        el::Mod().growWeight(1.f).alignItems(el::Align::Center).opacity(bar_op),
                        [&]() {
                          el::ui::InputProps filter_in;
                          filter_in.value = ctrl->sidebarFilter();
                          filter_in.placeholder = ctrl->tr(L"搜索会话", L"Search sessions");
                          filter_in.clearable = false;
                          filter_in.borderless = true;
                          filter_in.transparent = true;
                          filter_in.focusRing = false;
                          filter_in.autoFocus = ctrl->isSidebarSearchOpen();
                          filter_in.size = el::ControlSize::Sm;
                          filter_in.onChange = [ctrl](std::wstring val) {
                            ctrl->setSidebarFilter(std::move(val));
                          };
                          filter_in.onKeyDown = [ctrl](el::Event& ev) -> bool {
                            if (ev.vk == el::Key::kEscape) {
                              ctrl->setSidebarSearchOpen(false);
                              return true;
                            }
                            return false;
                          };
                          filter_in.onBlur = [ctrl]() {
                            if (ctrl->isSidebarSearchOpen() && ctrl->sidebarFilter().empty()) {
                              ctrl->setSidebarSearchOpen(false);
                            }
                          };
                          el::ui::Input(filter_in, el::Mod().growWeight(1.f));

                          renderHoverSurface(
                              el::LayoutKind::Row,
                              el::Mod()
                                  .fixedWidth(24.f)
                                  .fixedHeight(24.f)
                                  .alignItems(el::Align::Center)
                                  .justifyContent(el::Justify::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                              [ctrl](el::Event& ev) {
                                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                  ctrl->setSidebarSearchOpen(false);
                                  ev.stop();
                                  return true;
                                }
                                return false;
                              },
                              [&]() { renderDshIcon(DshIcon::CloseCircle, 14.f, pal.text_secondary); });
                        });
                  }
                });
          });
        }

        // 3) 右侧按钮组（独立 Key 隔离，确保搜索动画切换时不发生 Hook 槽位复用与重建）
        if (search_t < 0.99f) {
          const float actions_base_w = 92.f + extra_hdr_w;
          el::ui::Key(0x4844524143ULL, [&]() {
          el::Modifier act_mod = el::Mod().gapSize(4.f).alignItems(el::Align::Center).clipContent();
          if (search_t > 0.01f) {
            act_mod.fixedWidth(std::round(actions_base_w * (1.f - search_t)))
                .opacity(chrome_op)
                .translate(4.f * search_t, 0.f);
          }
          el::ui::Row(std::move(act_mod), [&]() {
            const bool can_locate = ctrl->canLocateActiveSession();
            renderDshTooltip(
                can_locate ? ctrl->tr(L"定位当前会话", L"Locate current session")
                           : ctrl->tr(L"暂无已打开的会话", L"No open session"),
                el::Placement::BelowCenter,
                [&]() {
                  renderSmallIconBtn(
                      28.f,
                      [&]() {
                        renderDshIcon(DshIcon::LocateCrosshair, 14.5f,
                                      can_locate ? pal.text_secondary : pal.text_muted);
                      },
                      can_locate ? std::function<void()>([ctrl]() { ctrl->locateActiveSession(); })
                                 : std::function<void()>{});
                },
                can_locate ? std::wstring_view(locate_sc) : std::wstring_view{}, 500, search_t > 0.05f);

            std::vector<el::ui::DropdownItem> view_items;
            auto makeHeader = [](std::wstring key, std::wstring_view lbl, bool divided) {
              el::ui::DropdownItem it;
              it.key = std::move(key);
              it.label = std::wstring(lbl);
              it.divided = divided;
              it.isHeader = true;
              return it;
            };
            view_items.push_back(makeHeader(L"hdr_group", ctrl->tr(L"分组方式", L"Group by"), false));
            view_items.push_back({L"grp_ws", std::wstring(ctrl->tr(L"按工作区", L"Workspace"))});
            view_items.push_back({L"grp_tree", std::wstring(ctrl->tr(L"按工作区树", L"Workspace tree"))});
            view_items.push_back({L"grp_flat", std::wstring(ctrl->tr(L"单列表", L"Flat list"))});

            // 动态注入所有已注册的外部插件侧栏分组模式（支持多插件具名并存）
            auto plugin_mode_icons = std::make_shared<std::unordered_map<std::wstring, std::string>>();
            for (const auto& pm : plugin_group_modes) {
              const std::wstring wkey = L"grp_plugin:" + utf::utf8ToWide(pm.full_mode_id);
              const std::wstring wlbl = utf::utf8ToWide(
                  ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
              view_items.push_back({wkey, wlbl});
              (*plugin_mode_icons)[wkey] = pm.icon.empty() ? "grid" : pm.icon;
            }

            if (active_mode_snap) {
              view_items.push_back(makeHeader(L"hdr_cat_view", ctrl->tr(L"分类展示", L"Category display"), true));
              if (active_mode_snap->supports_drill) {
                view_items.push_back({L"cat_view_tree", std::wstring(ctrl->tr(L"树形展开", L"Tree view"))});
                view_items.push_back({L"cat_view_drill", std::wstring(ctrl->tr(L"进入式视图", L"Drill-in view"))});
              }
              if (active_mode_snap->supports_nested_tree) {
                view_items.push_back({L"cat_toggle_nested", std::wstring(ctrl->tr(L"分组内保留目录树", L"Nested tree in groups"))});
              }
              if (ctrl->sidebarGroupView() != "drill" || !active_mode_snap->supports_drill) {
                view_items.push_back({L"cat_expand_all", std::wstring(ctrl->tr(L"全部展开", L"Expand all"))});
                view_items.push_back({L"cat_collapse_all", std::wstring(ctrl->tr(L"全部折叠", L"Collapse all"))});
              }
              if (active_mode_snap->supports_create) {
                view_items.push_back({L"cat_create", std::wstring(ctrl->tr(L"新建分类…", L"New category…"))});
              }
              if (!active_mode_snap->manage_page_id.empty()) {
                view_items.push_back({L"cat_manage", std::wstring(ctrl->tr(L"管理分类…", L"Manage categories…"))});
              }
            }

            auto view_plugin_menus = std::make_shared<std::unordered_map<std::wstring, plugin::ContributedMenuItem>>();
            if (!frame_ctx.viewOptionPluginMenus().empty()) {
              bool first_vpm = true;
              for (const auto& pm : frame_ctx.viewOptionPluginMenus()) {
                if (!evalPluginMenuWhen(pm.when, hdr_eval_ctx)) continue;
                const std::wstring wkey = L"vpm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
                const std::wstring wlbl = utf::utf8ToWide(
                    ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
                view_items.push_back({wkey, wlbl, {}, pm.disabled, pm.divided || first_vpm, pm.danger});
                (*view_plugin_menus)[wkey] = pm;
                first_vpm = false;
              }
            }

            view_items.push_back(makeHeader(L"hdr_order", ctrl->tr(L"排序方式", L"Order by"), true));
            view_items.push_back({L"ord_manual", std::wstring(ctrl->tr(L"手动排序", L"Manual"))});
            view_items.push_back({L"ord_updated", std::wstring(ctrl->tr(L"最近更新", L"Last updated"))});
            view_items.push_back(makeHeader(L"hdr_filter", ctrl->tr(L"筛选会话", L"Filter sessions"), true));
            view_items.push_back({L"flt_active", std::wstring(ctrl->tr(L"隐藏已归档", L"Hide archived"))});
            view_items.push_back({L"flt_all", std::wstring(ctrl->tr(L"全部对话（显示已归档）", L"All (show archived)"))});
            view_items.push_back({L"flt_arch", std::wstring(ctrl->tr(L"仅显示已归档", L"Archived only"))});

            el::ui::DropdownProps vdp;
            vdp.items = &view_items;
            vdp.placement = el::Placement::BelowEnd;
            vdp.dense = true;
            vdp.minWidth = 236.f;
            const DshPalette* pal_ptr_v = &pal;
            vdp.itemSlot = [ctrl, pal_ptr_v, active_plugin_mode, plugin_mode_icons, view_plugin_menus](const el::ui::DropdownItem& item) {
              const DshPalette& pal = *pal_ptr_v;
              if (item.isHeader) {
                el::ui::Row(
                    el::Mod()
                        .fillMaxWidth()
                        .fillMaxHeight()
                        .padding(8.f, 0.f)
                        .alignItems(el::Align::Center),
                    [&]() {
                      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                      hf.size = 11.5f;
                      hf.weight = 500;
                      el::ui::TextProps hp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                      hp.fontSpec = &hf;
                      hp.wrap = false;
                      hp.maxLines = 1;
                      el::ui::Text(hp, el::Mod().growWeight(1.f));
                    });
                return;
              }
              DshIcon ic = DshIcon::FolderOpen;
              std::string plugin_ic;
              bool checked = false;
              const bool builtin_active = active_plugin_mode.empty();
              if (item.key == L"grp_ws") {
                ic = DshIcon::FolderOpen;
                checked = builtin_active && (ctrl->sessionGroupMode() == SessionGroupMode::ByWorkspace);
              } else if (item.key == L"grp_tree") {
                ic = DshIcon::WorkspaceTree;
                checked = builtin_active && (ctrl->sessionGroupMode() == SessionGroupMode::WorkspaceTree);
              } else if (item.key == L"grp_flat") {
                ic = DshIcon::FlatList;
                checked = builtin_active && (ctrl->sessionGroupMode() == SessionGroupMode::Flat);
              } else if (item.key.starts_with(L"grp_plugin:")) {
                const std::string mid = utf::wideToUtf8(item.key.substr(11));
                checked = (active_plugin_mode == mid);
                if (auto it = plugin_mode_icons->find(item.key); it != plugin_mode_icons->end()) {
                  plugin_ic = it->second;
                } else {
                  plugin_ic = "grid";
                }
              } else if (item.key == L"cat_view_tree") {
                ic = DshIcon::WorkspaceTree;
                checked = (ctrl->sidebarGroupView() != "drill");
              } else if (item.key == L"cat_view_drill") {
                ic = DshIcon::FolderOpen;
                checked = (ctrl->sidebarGroupView() == "drill");
              } else if (item.key == L"cat_toggle_nested") {
                ic = DshIcon::LayersStack;
                checked = ctrl->sidebarGroupNested();
              } else if (item.key == L"cat_expand_all" || item.key == L"cat_collapse_all") {
                ic = DshIcon::ChevronsUpDown;
              } else if (item.key == L"cat_create") {
                ic = DshIcon::PlusThin;
              } else if (item.key == L"cat_manage") {
                ic = DshIcon::SettingsGear;
              } else if (auto vit = view_plugin_menus->find(item.key); vit != view_plugin_menus->end()) {
                plugin_ic = vit->second.icon.empty() ? "puzzle" : vit->second.icon;
                checked = vit->second.checked;
              } else if (item.key == L"ord_manual") {
                ic = DshIcon::ChevronsUpDown;
                checked = (ctrl->sessionOrderMode() == SessionOrderMode::Manual);
              } else if (item.key == L"ord_updated") {
                ic = DshIcon::CalendarClock;
                checked = (ctrl->sessionOrderMode() == SessionOrderMode::Updated);
              } else if (item.key == L"flt_active") {
                ic = DshIcon::ArchiveOff;
                checked = (ctrl->sessionFilterMode() == SessionFilterMode::Active);
              } else if (item.key == L"flt_all") {
                ic = DshIcon::QueueChat;
                checked = (ctrl->sessionFilterMode() == SessionFilterMode::All);
              } else if (item.key == L"flt_arch") {
                ic = DshIcon::ArchiveCheck;
                checked = (ctrl->sessionFilterMode() == SessionFilterMode::Archived);
              }

              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .fillMaxHeight()
                      .padding(8.f, 0.f)
                      .gapSize(6.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    const el::Color ic_col = checked ? pal.text_primary : pal.text_secondary;
                    if (!plugin_ic.empty()) renderPluginSemanticIcon(plugin_ic, 14.f, ic_col);
                    else renderDshIcon(ic, 14.f, ic_col);
                    el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                    mf.size = 13.f;
                    mf.weight = checked ? 500 : 400;
                    el::ui::TextProps tp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    tp.fontSpec = &mf;
                    tp.wrap = false;
                    tp.maxLines = 1;
                    el::ui::Text(tp, el::Mod().growWeight(1.f));
                    el::ui::Box(
                        el::Mod().fixedWidth(16.f).fixedHeight(16.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                        [&]() {
                          if (checked) renderDshIcon(DshIcon::CheckMark, 13.f, pal.text_primary);
                        });
                  });
            };
            vdp.onVisibleChange = [view_menu_open, hc_group](bool open) mutable {
              view_menu_open.set(open);
              hc_group->setMenuOpen("hdr-view", open);
            };
            std::optional<plugin::SidebarGroupModeSnapshot> active_mode_copy;
            if (active_mode_snap) active_mode_copy = *active_mode_snap;
            vdp.onCommand = [ctrl, active_mode_snap = std::move(active_mode_copy), view_plugin_menus](std::wstring k) {
              if (k == L"grp_ws") ctrl->setSessionGroupMode(SessionGroupMode::ByWorkspace);
              else if (k == L"grp_tree") ctrl->setSessionGroupMode(SessionGroupMode::WorkspaceTree);
              else if (k == L"grp_flat") ctrl->setSessionGroupMode(SessionGroupMode::Flat);
              else if (k.starts_with(L"grp_plugin:")) {
                ctrl->setPluginSidebarGroupMode(utf::wideToUtf8(k.substr(11)));
              } else if (k == L"cat_view_tree") {
                ctrl->setSidebarGroupView("tree");
              } else if (k == L"cat_view_drill") {
                ctrl->setSidebarGroupView("drill");
              } else if (k == L"cat_toggle_nested") {
                ctrl->setSidebarGroupNested(!ctrl->sidebarGroupNested());
              } else if ((k == L"cat_expand_all" || k == L"cat_collapse_all") && active_mode_snap.has_value()) {
                std::vector<std::string> gids;
                gids.reserve(active_mode_snap->groups.size() + 1);
                for (const auto& g : active_mode_snap->groups) gids.push_back(g.id);
                gids.push_back("__unassigned__");
                ctrl->setAllSidebarGroupsCollapsed(active_mode_snap->full_mode_id, gids, k == L"cat_collapse_all");
              } else if (k == L"cat_create" && active_mode_snap.has_value()) {
                ctrl->uiPluginHost().dispatchSlotAction(active_mode_snap->plugin_id, "sidebar.workspace_groups",
                                                        "create_group", {{"modeId", active_mode_snap->mode_id}});
              } else if (k == L"cat_manage" && active_mode_snap.has_value() &&
                         !active_mode_snap->manage_page_id.empty()) {
                ctrl->navigateMainPage(MainPage::PluginPage, active_mode_snap->manage_page_id);
              } else if (auto vit = view_plugin_menus->find(k); vit != view_plugin_menus->end()) {
                ctrl->uiPluginHost().dispatchSlotAction(vit->second.plugin_id, "sidebar.view_options",
                                                        vit->second.action_id, {{"menuId", vit->second.menu_id}});
              } else if (k == L"ord_manual") ctrl->setSessionOrderMode(SessionOrderMode::Manual);
              else if (k == L"ord_updated") ctrl->setSessionOrderMode(SessionOrderMode::Updated);
              else if (k == L"flt_active") ctrl->setSessionFilterMode(SessionFilterMode::Active);
              else if (k == L"flt_all") ctrl->setSessionFilterMode(SessionFilterMode::All);
              else if (k == L"flt_arch") ctrl->setSessionFilterMode(SessionFilterMode::Archived);
            };
            renderDshTooltip(
                ctrl->tr(L"视图选项", L"View options"),
                el::Placement::BelowCenter,
                [&]() {
                  el::ui::Dropdown(vdp, [&]() {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod()
                            .fixedWidth(28.f)
                            .fixedHeight(28.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center)
                            .cursorShape(el::CursorShape::Hand),
                        view_menu_open.get() ? pal.bg_hover : el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f, {},
                        [&]() { renderDshIcon(DshIcon::SlidersFilter, 14.f, pal.text_secondary); });
                  });
                },
                {}, 500, view_menu_open.get() || search_t > 0.05f);

            std::vector<el::ui::DropdownItem> add_ws_items = {
                {L"local", std::wstring(ctrl->tr(L"打开本地文件夹…", L"Open Local Folder…"))},
                {L"ssh_ws", std::wstring(ctrl->tr(L"连接远程 SSH 工作区…", L"Connect Remote SSH Workspace…"))},
                {L"ssh_cfg", std::wstring(ctrl->tr(L"管理 SSH 远程主机…", L"Manage SSH Hosts…")), {}, false, true},
            };
            auto add_plugin_menus = std::make_shared<std::unordered_map<std::wstring, plugin::ContributedMenuItem>>();
            auto overflow_ws_hdr =
                std::make_shared<std::unordered_map<std::wstring, plugin::WorkspaceHeaderActionItem>>();
            if (!frame_ctx.headerAddPluginMenus().empty()) {
              bool first_apm = true;
              for (const auto& pm : frame_ctx.headerAddPluginMenus()) {
                if (!evalPluginMenuWhen(pm.when, hdr_eval_ctx)) continue;
                const std::wstring wkey = L"apm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
                const std::wstring wlbl = utf::utf8ToWide(
                    ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
                add_ws_items.push_back({wkey, wlbl, {}, pm.disabled, pm.divided || first_apm, pm.danger});
                (*add_plugin_menus)[wkey] = pm;
                first_apm = false;
              }
            }
            if (ws_hdr_actions.size() > max_inline_ws_hdr) {
              const bool busy_loading = ctrl->isLoadingSessions();
              const bool is_en = ctrl->isEnglish();
              bool first_ov = true;
              for (size_t i = max_inline_ws_hdr; i < ws_hdr_actions.size(); ++i) {
                const auto& act = ws_hdr_actions[i];
                const std::wstring wkey = L"wsha:" + utf::utf8ToWide(act.plugin_id + ":" + act.id);
                std::string_view raw_lbl = pickLocalizedPluginText(is_en, act.label_zh, act.label_en);
                if (raw_lbl.empty()) raw_lbl = pickLocalizedPluginText(is_en, act.tooltip_zh, act.tooltip_en);
                if (raw_lbl.empty()) raw_lbl = act.id;
                add_ws_items.push_back(
                    {wkey, utf::utf8ToWide(raw_lbl), {}, act.disabled || busy_loading, first_ov, false});
                (*overflow_ws_hdr)[wkey] = act;
                first_ov = false;
              }
            }
            el::ui::DropdownProps adp;
            adp.items = &add_ws_items;
            adp.placement = el::Placement::BelowEnd;
            adp.minWidth = 220.f;
            adp.onVisibleChange = [add_menu_open, hc_group](bool open) mutable {
              add_menu_open.set(open);
              hc_group->setMenuOpen("hdr-add", open);
            };
            const DshPalette* pal_ptr = &pal;
            adp.itemSlot = [pal_ptr, add_plugin_menus, overflow_ws_hdr](const el::ui::DropdownItem& item) {
              const DshPalette& pal = *pal_ptr;
              DshIcon ic = DshIcon::FolderPlus;
              std::string plugin_ic;
              if (item.key == L"ssh_ws") ic = DshIcon::TerminalPrompt;
              else if (item.key == L"ssh_cfg") ic = DshIcon::SettingsGear;
              else if (auto it = add_plugin_menus->find(item.key); it != add_plugin_menus->end()) {
                plugin_ic = it->second.icon.empty() ? "plus" : it->second.icon;
              } else if (auto oit = overflow_ws_hdr->find(item.key); oit != overflow_ws_hdr->end()) {
                plugin_ic = oit->second.icon.empty() ? "puzzle" : oit->second.icon;
              }
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .fillMaxHeight()
                      .padding(8.f, 0.f)
                      .gapSize(6.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    if (!plugin_ic.empty()) renderPluginSemanticIcon(plugin_ic, 14.f, pal.text_secondary);
                    else renderDshIcon(ic, 14.f, pal.text_secondary);
                    el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                    mf.size = 13.f;
                    el::ui::TextProps tp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    tp.fontSpec = &mf;
                    tp.wrap = false;
                    tp.maxLines = 1;
                    el::ui::Text(tp, el::Mod().growWeight(1.f));
                  });
            };
            adp.onCommand = [ctrl, active_plugin_mode, active_drill_id, hdr_eval_ctx, add_plugin_menus,
                             overflow_ws_hdr](std::wstring k) {
              if (k == L"local") {
                if (hdr_eval_ctx.in_drill_mode && !active_drill_id.empty() && active_drill_id != "__unassigned__") {
                  (void)ctrl->pickAndAddWorkspaceFolderForGroup(active_plugin_mode, active_drill_id);
                } else {
                  ctrl->pickAndAddWorkspaceFolder();
                }
              } else if (k == L"ssh_ws") {
                if (hdr_eval_ctx.in_drill_mode && !active_drill_id.empty() && active_drill_id != "__unassigned__") {
                  ctrl->openSshWorkspaceModalForGroup(active_plugin_mode, active_drill_id);
                } else {
                  ctrl->openSshWorkspaceModal();
                }
              } else if (k == L"ssh_cfg") {
                ctrl->openSettings(SettingsSection::Ssh);
              } else if (auto it = add_plugin_menus->find(k); it != add_plugin_menus->end()) {
                ctrl->uiPluginHost().dispatchSlotAction(it->second.plugin_id, "sidebar.header_add",
                                                        it->second.action_id, {{"menuId", it->second.menu_id}});
              } else if (auto oit = overflow_ws_hdr->find(k); oit != overflow_ws_hdr->end()) {
                ctrl->uiPluginHost().dispatchSlotAction(oit->second.plugin_id, "sidebar.workspaces.header.action",
                                                        oit->second.action_id, nlohmann::json::object());
              }
            };
            renderDshTooltip(
                ctrl->tr(L"添加工作区", L"Add workspace"),
                el::Placement::BelowCenter,
                [&]() {
                  el::ui::Dropdown(adp, [&]() {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod()
                            .fixedWidth(28.f)
                            .fixedHeight(28.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center)
                            .cursorShape(el::CursorShape::Hand),
                        add_menu_open.get() ? pal.bg_hover : el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f, {},
                        [&]() { renderDshIcon(DshIcon::FolderPlus, 14.5f, pal.text_secondary); });
                  });
                },
                add_ws_sc, 500, add_menu_open.get() || search_t > 0.05f);

            // 紧接添加按钮之后渲染外部插件注册的 sidebar.workspaces.header.action 插槽动作
            const bool busy = ctrl->isLoadingSessions();
            for (size_t i = 0; i < max_inline_ws_hdr; ++i) {
              const auto& act = ws_hdr_actions[i];
              const uint64_t akey = fnv1a64Pair(act.plugin_id, act.id, 0x5753484100000000ULL ^ 14695981039346656037ULL);
              el::ui::Key(akey, [&]() {
                std::string_view raw_tip = pickLocalizedPluginText(ctrl->isEnglish(), act.tooltip_zh, act.tooltip_en);
                if (raw_tip.empty()) raw_tip = pickLocalizedPluginText(ctrl->isEnglish(), act.label_zh, act.label_en);
                const std::wstring tip = utf::utf8ToWide(raw_tip);
                const std::string icon_name = act.icon.empty() ? "puzzle" : act.icon;
                const bool disabled = act.disabled || busy;
                renderDshTooltip(
                    tip, el::Placement::BelowCenter,
                    [&]() {
                      renderSmallIconBtn(
                          28.f,
                          [&]() {
                            renderPluginSemanticIcon(icon_name, 14.f,
                                                     disabled ? pal.text_muted : pal.text_secondary);
                          },
                          disabled
                              ? std::function<void()>{}
                              : std::function<void()>([ctrl, pid = act.plugin_id, aid = act.action_id]() {
                                  ctrl->uiPluginHost().dispatchSlotAction(
                                      pid, "sidebar.workspaces.header.action", aid, nlohmann::json::object());
                                }));
                    },
                    {}, 500, tip.empty() || search_t > 0.05f);
              });
            }
          });
          });
        }
      });
  });
}

namespace {

// 将 provider 的 UTF-16 half-open 高亮偏移映射到当前平台 wchar_t 下标。
size_t searchWideIndexAtUtf16(const std::wstring& text, size_t utf16_units) {
  if constexpr (sizeof(wchar_t) == 2) {
    return std::min(utf16_units, text.size());
  } else {
    size_t units = 0;
    size_t index = 0;
    while (index < text.size() && units < utf16_units) {
      units += static_cast<uint32_t>(text[index]) > 0xFFFFu ? 2 : 1;
      ++index;
    }
    return index;
  }
}

std::vector<std::pair<size_t, size_t>> searchHighlightWideSpans(
    const std::wstring& snippet, const std::vector<std::pair<size_t, size_t>>& utf16_spans) {
  size_t total_units = snippet.size();
  if constexpr (sizeof(wchar_t) != 2) {
    total_units = 0;
    for (const wchar_t ch : snippet) total_units += static_cast<uint32_t>(ch) > 0xFFFFu ? 2 : 1;
  }
  std::vector<std::pair<size_t, size_t>> spans;
  for (const auto& [start, end] : utf16_spans) {
    const size_t s = std::min(start, total_units);
    const size_t e = std::min(end, total_units);
    if (s >= e) continue;
    const size_t ws = searchWideIndexAtUtf16(snippet, s);
    const size_t we = searchWideIndexAtUtf16(snippet, e);
    if (ws < we) spans.emplace_back(ws, we);
  }
  std::sort(spans.begin(), spans.end());
  std::vector<std::pair<size_t, size_t>> merged;
  for (const auto& span : spans) {
    if (!merged.empty() && span.first <= merged.back().second) {
      merged.back().second = std::max(merged.back().second, span.second);
    } else {
      merged.push_back(span);
    }
  }
  return merged;
}

void renderSearchSnippet(const std::wstring& snippet,
                         const std::vector<std::pair<size_t, size_t>>& highlights,
                         el::TokenId base_color,
                         const el::FontSpec& font,
                         el::Modifier mod) {
  const auto spans = searchHighlightWideSpans(snippet, highlights);
  if (spans.empty()) {
    el::ui::TextProps tp{snippet, el::Tk::kFontBase, base_color};
    tp.fontSpec = &font;
    tp.maxLines = 1;
    tp.ellipsis = true;
    tp.wrap = false;
    el::ui::Text(tp, std::move(mod));
    return;
  }
  std::vector<std::pair<std::wstring_view, bool>> segments;
  size_t cursor = 0;
  for (const auto& [start, end] : spans) {
    if (start > cursor) segments.emplace_back(std::wstring_view(snippet).substr(cursor, start - cursor), false);
    segments.emplace_back(std::wstring_view(snippet).substr(start, end - start), true);
    cursor = end;
  }
  if (cursor < snippet.size()) segments.emplace_back(std::wstring_view(snippet).substr(cursor), false);
  el::ui::Row(std::move(mod).clipContent().alignItems(el::Align::Center), [&]() {
    for (size_t i = 0; i < segments.size(); ++i) {
      const bool last = i + 1 == segments.size();
      const bool highlighted = segments[i].second;
      el::FontSpec seg_font = font;
      if (highlighted) seg_font.weight = 600;
      el::ui::TextProps tp{std::wstring(segments[i].first), el::Tk::kFontBase,
                           highlighted ? el::Tk::kColorPrimary : base_color};
      tp.fontSpec = &seg_font;
      tp.maxLines = 1;
      tp.wrap = false;
      tp.ellipsis = last;
      el::Modifier seg_mod = last ? el::Mod().growWeight(1.f) : el::Mod();
      el::ui::Text(tp, std::move(seg_mod));
    }
  });
}

}  // namespace


void renderSearchResultItemRow(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const SessionListRow& row,
                               bool selected,
                               const SidebarFrameCtx& frame_ctx) {
  auto hovered = el::ui::UseState(false);
  const SessionRowBadge badge = resolveSessionRowBadge(ctrl, row, frame_ctx);
  const float ws_max_w = std::max(64.f, (ctrl->sidebarWidth() - 56.f) * 0.4f);

  el::ui::Box(el::Mod().fillMaxWidth().padding(kSidebarRowInsetX, 0.f), [&]() {
    el::ui::Stack(
        el::Mod().fillMaxWidth().minSize(0.f, 48.f).cursorShape(el::CursorShape::Hand),
        [ctrl, id = row.id, hovered](el::Event& ev) mutable {
          if (ev.type == el::EventType::PointerEnter) {
            if (!hovered.peek()) hovered.set(true);
          } else if (ev.type == el::EventType::PointerLeave) {
            if (hovered.peek()) hovered.set(false);
          } else if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            ctrl->revealAndSelectSession(id);
            return true;
          }
          return false;
        },
        [&]() {
          // 内层 Scope 隔离搜索结果行悬停背景与取消归档按钮，避免指针划过重建整页搜索列表
          el::ui::Scope([&]() {
            const bool is_hover = hovered.get();
            const el::Color row_bg = (selected || is_hover) ? pal.bg_hover : el::Color(0u);
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .minSize(0.f, 48.f)
                    .background(row_bg)
                    .radius(16.f)
                    .padding(kSidebarRowPadL, 4.f)
                    .gapSize(2.f)
                    .justifyContent(el::Justify::Center),
                [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    renderSessionLeadingSlot(pal, badge);
                    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                    tf.size = 14.f;
                    tf.weight = 400;
                    el::ui::TextProps tp{row.title, el::Tk::kFontBase,
                                         row.archived ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary};
                    tp.fontSpec = &tf;
                    tp.maxLines = 1;
                    tp.ellipsis = true;
                    el::ui::Text(tp, el::Mod().growWeight(1.f));

                    if (row.archived && is_hover) {
                      renderDshTooltip(
                          ctrl->tr(L"取消归档", L"Unarchive"),
                          el::Placement::BelowEnd,
                          [&]() {
                            renderRowInlineIconBtn(
                                20.f, DshIcon::Unarchive, 14.f, pal.text_tertiary, pal.text_primary,
                                [ctrl, sid = row.id]() { ctrl->setSessionArchived(sid, false); });
                          });
                    }
                  });

                  // .searchResultMeta：工作区名（最多 40% 宽）与内容摘要分列 6px 间距
                  el::ui::Row(
                      el::Mod().fillMaxWidth().padding(22.f, 0.f, 0.f, 0.f).gapSize(6.f).alignItems(el::Align::Center),
                      [&]() {
                        const std::wstring ws_lbl = row.workspace_label.empty()
                                                        ? std::wstring(ctrl->tr(L"未分组", L"Ungrouped"))
                                                        : row.workspace_label;
                        el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                        sf.size = 12.f;
                        el::ui::TextProps wp{ws_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                        wp.fontSpec = &sf;
                        wp.maxLines = 1;
                        wp.ellipsis = true;
                        if (row.search_snippet.empty()) {
                          el::ui::Text(wp, el::Mod().fillMaxWidth());
                        } else {
                          el::ui::Text(wp, el::Mod().maxSize(ws_max_w, 22.f));
                          const el::TokenId snip_color = row.archived ? el::Tk::kColorTextPlaceholder
                                                                      : el::Tk::kColorTextSecondary;
                          renderSearchSnippet(row.search_snippet, row.search_highlights, snip_color, sf,
                                              el::Mod().growWeight(1.f));
                        }
                      });
                });
          });
        });
  });
}

// 渲染搜索结果列表（顶部匹配分类快捷入口 + 缓存 4 档模糊评分合并结果 + 50 条截断提示 + 骨架屏与空态）
void renderSidebarSearchResults(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                const std::wstring& filter,
                                const std::string& active_id,
                                const SidebarFrameCtx& frame_ctx) {
  renderSidebarSearchGroupShortcuts(ctrl, pal, filter, frame_ctx);

  struct SearchRankCache {
    uint64_t rev = 0;
    std::wstring query;
    SessionFilterMode filter_mode = SessionFilterMode::Active;
    bool remote_has_more = false;
    size_t session_count = 0;
    SidebarSearchResultSet result;
  };
  auto cache = el::ui::UseMemo<std::shared_ptr<SearchRankCache>>(
      0x53524348u, []() { return std::make_shared<SearchRankCache>(); });

  const auto& sessions = ctrl->sessions();
  const uint64_t cur_rev = ctrl->sidebarSearchRev();
  const SessionFilterMode cur_fmode = ctrl->sessionFilterMode();
  const bool cur_remote_more = ctrl->isSidebarSearchRemoteHasMore();
  if (cache->rev != cur_rev || cache->filter_mode != cur_fmode ||
      cache->remote_has_more != cur_remote_more || cache->session_count != sessions.size() ||
      cache->query != filter) {
    cache->rev = cur_rev;
    cache->query = filter;
    cache->filter_mode = cur_fmode;
    cache->remote_has_more = cur_remote_more;
    cache->session_count = sessions.size();
    cache->result = rankSidebarSearchMatches(
        sessions, filter, cur_fmode, cur_remote_more, kSidebarSearchResultLimit);
  }
  const SidebarSearchResultSet& res = cache->result;

  for (const auto& hit : res.items) {
    if (hit.session_index >= sessions.size()) continue;
    const auto& row = sessions[hit.session_index];
    const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == active_id);
    el::ui::Key(sidebarKeyHash("sr:", row.id), [&]() {
      renderSearchResultItemRow(ctrl, pal, row, selected, frame_ctx);
    });
  }

  if (ctrl->isSidebarSearching()) {
    el::ui::Key(0x534B32u, [&]() { renderSearchSkeletonRow(pal.bg_skeleton); });
    if (res.items.empty()) {
      el::ui::Key(0x534B33u, [&]() { renderSearchSkeletonRow(pal.bg_skeleton); });
    }
  } else if (res.items.empty()) {
    el::ui::Box(el::Mod().fillMaxWidth().padding(kSidebarRowInsetX + kSidebarRowPadL, 16.f), [&]() {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 13.f;
      el::ui::TextProps ep{ctrl->tr(L"无匹配会话", L"No matching sessions"),
                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      ep.fontSpec = &ef;
      el::ui::Text(ep);
    });
  } else if (res.has_more) {
    el::ui::Box(el::Mod().fillMaxWidth().padding(kSidebarRowInsetX + kSidebarRowPadL, 10.f), [&]() {
      el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
      mf.size = 12.f;
      el::ui::TextProps mp{
          ctrl->tr(L"仅显示前 50 条结果，请输入更精确的关键词",
                   L"Showing top 50 results. Refine your search for more."),
          el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      mp.fontSpec = &mf;
      el::ui::Text(mp);
    });
  }
}

}  // namespace dsh::ui
