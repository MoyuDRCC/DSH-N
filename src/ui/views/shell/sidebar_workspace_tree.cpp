#include "ui/views/shell/shell_views.h"

#include "ui/state/session_log_ops.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/shell/sidebar_internal.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

constexpr size_t kSessionWatermarkBase = 5;
constexpr size_t kSessionWatermarkAutoMax = 50;

// 拖拽排序跟手半透明幽灵预览卡片（对齐原版 useRowDragPreview：不吃命中、跟随指针微偏移）
struct DragPreviewVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  float radius = 12.f;
};

void drawDragPreviewSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DragPreviewVisual*>(vp);
  const bool dark = el::Theme::current().dark();
  const el::Color black(0xFF000000u);
  cv.drawShadow(v.bounds, v.radius, 14.f, 0.f, 4.f, black.withAlpha(dark ? 0.36f : 0.14f));
  cv.fillRoundRect(v.bounds, v.radius, v.bg);
  cv.strokeRoundRect(v.bounds, v.radius, v.border, 1.f);
}

void renderSidebarDragPreviewOverlay(const std::shared_ptr<SidebarDragState>& drag,
                                     const DshPalette& pal) {
  if (!drag || !drag->active || drag->preview_title.empty()) return;
  auto vis = std::make_shared<DragPreviewVisual>();
  vis->bg = pal.bg_sidebar;
  vis->border = el::Theme::current().dark() ? el::Color(0x1EFFFFFFu) : el::Color(0x14000000u);
  vis->radius = 12.f;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Tooltip;
  spec.layout = el::LayoutKind::Row;
  spec.visual = vis;
  spec.draw = drawDragPreviewSurface;
  spec.hitTestable = false;
  spec.inert = true;

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZTooltip));
  os.placement = el::Placement::AtPoint;
  os.at = {drag->pointer_x + 12.f, std::max(8.f, drag->pointer_y - 16.f)};
  os.modal = false;
  os.dismissOnOutsideClick = false;

  el::Modifier mod = el::Mod()
                         .fixedWidth(220.f)
                         .fixedHeight(32.f)
                         .padding(10.f, 0.f)
                         .gapSize(6.f)
                         .alignItems(el::Align::Center)
                         .opacity(0.92f);

  el::EmitOverlay(os, spec, std::move(mod), [&]() {
    renderDshIcon(drag->preview_icon, 14.f, pal.text_tertiary);
    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
    tf.size = 13.5f;
    tf.weight = 400;
    el::ui::TextProps tp{drag->preview_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    tp.fontSpec = &tf;
    tp.maxLines = 1;
    tp.ellipsis = true;
    el::ui::Text(tp, el::Mod().growWeight(1.f));
  });
}

// 渲染顶部「工作区 / 会话」标题行 + 180ms 联动搜索胶囊 + 定位当前会话 + 3 组视图选项 + 添加工作区下拉
void renderWorkspaceSectionHeader(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  const std::shared_ptr<HoverCardGroupState>& hc_group) {
  auto search_anim = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
      1u, []() { return std::make_shared<SmoothTransition>(); });
  const float search_t =
      stepSmoothTransition(search_anim, ctrl->isSidebarSearchOpen() ? 1.f : 0.f, 180.0);
  const float chrome_op = std::clamp(1.f - search_t / 0.67f, 0.f, 1.f);
  const float bar_op = std::clamp((search_t - 0.15f) / 0.85f, 0.f, 1.f);

  const std::string active_plugin_mode = ctrl->activePluginGroupModeId();
  const bool is_flat = active_plugin_mode.empty() && (ctrl->sessionGroupMode() == SessionGroupMode::Flat);
  auto contrib_store = ctrl->uiPluginHost().uiContributions();
  const auto plugin_group_modes =
      contrib_store ? contrib_store->listSidebarGroupModes() : std::vector<plugin::SidebarGroupModeSnapshot>{};
  std::optional<plugin::SidebarGroupModeSnapshot> active_mode_snap;
  for (const auto& m : plugin_group_modes) {
    if (m.full_mode_id == active_plugin_mode) {
      active_mode_snap = m;
      break;
    }
  }
  const std::string active_drill_id =
      active_mode_snap.has_value() ? ctrl->sidebarGroupDrillId(active_plugin_mode) : std::string{};
  PluginMenuEvalCtx hdr_eval_ctx;
  hdr_eval_ctx.has_groups = active_mode_snap.has_value() ? !active_mode_snap->groups.empty()
                                                         : !plugin_group_modes.empty();
  hdr_eval_ctx.in_group_mode = active_mode_snap.has_value();
  hdr_eval_ctx.in_drill_mode = active_mode_snap.has_value() && ctrl->sidebarGroupView() == "drill" &&
                               active_mode_snap->supports_drill && !active_drill_id.empty();
  auto view_menu_open = el::ui::UseState(false);
  auto add_menu_open = el::ui::UseState(false);
  if (view_menu_open.get()) hc_group->keepMenuAlive("hdr-view");
  if (add_menu_open.get()) hc_group->keepMenuAlive("hdr-add");

  const std::wstring search_sc = formatShortcutDisplay(ctrl->config(), "sidebar.search");
  const std::wstring locate_sc = formatShortcutDisplay(ctrl->config(), "sidebar.locateSession");
  const std::wstring add_ws_sc = formatShortcutDisplay(ctrl->config(), "workspace.add");
  const float pad_l = 9.f - 5.f * search_t;
  const float pad_r = 2.f + 2.f * search_t;
  const float hdr_gap = 4.f * (1.f - search_t);

  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(36.f)
          .padding(pad_l, 0.f, pad_r, 0.f)
          .alignItems(el::Align::Center)
          .gapSize(hdr_gap)
          .clipContent(),
      [&]() {
        // 1) 左侧标题：随 search_t 平滑收缩、左移 4px 并在前 120ms 淡出
        if (search_t < 0.99f) {
          el::Modifier lbl_mod = el::Mod().alignItems(el::Align::Center).clipContent();
          if (search_t <= 0.01f) {
            lbl_mod.growWeight(1.f);
          } else {
            const float rest_w = std::max(0.f, (ctrl->sidebarWidth() - 152.f) * (1.f - search_t));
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
            el::ui::Text(wp);
          });
        }

        // 2) 中间搜索控件：静态为 28×28 搜索按钮，展开过程原地扩宽撑满（高度 28→32px、边框淡入）
        if (search_t <= 0.01f) {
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
        } else {
          const float search_h = std::round(28.f + 4.f * search_t);
          const float border_alpha =
              (static_cast<float>(pal.border_l4.a()) / 255.f) * search_t;
          el::ui::Row(
              el::Mod()
                  .growWeight(1.f)
                  .fixedHeight(search_h)
                  .background(el::Color(0u))
                  .border(pal.border_l4.withAlpha(border_alpha), 1.f)
                  .radius(8.f + 4.f * search_t)
                  .padding(8.f, 0.f, 4.f, 0.f)
                  .gapSize(4.f)
                  .alignItems(el::Align::Center)
                  .clipContent(),
              [&]() {
                renderVecIcon(L"search", 14.f, pal.text_tertiary);
                if (search_t > 0.25f) {
                  el::ui::Row(
                      el::Mod().growWeight(1.f).alignItems(el::Align::Center).opacity(bar_op),
                      [&]() {
                        el::ui::InputProps filter_in;
                        filter_in.value = ctrl->sidebarFilter();
                        filter_in.placeholder =
                            ctrl->tr(L"搜索会话名称", L"Search session titles");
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
        }

        // 3) 右侧按钮组（定位当前会话 + 视图选项 + 添加工作区下拉）：随 search_t 收缩、右移 4px 并在前 120ms 淡出
        if (search_t < 0.99f) {
          el::Modifier act_mod = el::Mod().gapSize(4.f).alignItems(el::Align::Center).clipContent();
          if (search_t > 0.01f) {
            act_mod.fixedWidth(std::round(92.f * (1.f - search_t)))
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

            // 当前处于外部插件分组模式时，提供与分组正交的展示控制（树形/进入式、桶内嵌套、全部展开/折叠、管理页）
            if (active_mode_snap.has_value()) {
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

            // 注入插件注册到 sidebar.view_options 的附加菜单项
            auto view_plugin_menus = std::make_shared<std::unordered_map<std::wstring, plugin::ContributedMenuItem>>();
            if (contrib_store) {
              bool first_vpm = true;
              for (const auto& pm : contrib_store->listMenus("sidebar.view_options")) {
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
            vdp.itemSlot = [ctrl, pal, active_plugin_mode, plugin_mode_icons, view_plugin_menus](const el::ui::DropdownItem& item) {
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
            vdp.onCommand = [ctrl, active_mode_snap, view_plugin_menus](std::wstring k) {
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
            if (contrib_store) {
              bool first_apm = true;
              for (const auto& pm : contrib_store->listMenus("sidebar.header_add")) {
                if (!evalPluginMenuWhen(pm.when, hdr_eval_ctx)) continue;
                const std::wstring wkey = L"apm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
                const std::wstring wlbl = utf::utf8ToWide(
                    ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
                add_ws_items.push_back({wkey, wlbl, {}, pm.disabled, pm.divided || first_apm, pm.danger});
                (*add_plugin_menus)[wkey] = pm;
                first_apm = false;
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
            adp.itemSlot = [pal, add_plugin_menus](const el::ui::DropdownItem& item) {
              DshIcon ic = DshIcon::FolderPlus;
              std::string plugin_ic;
              if (item.key == L"ssh_ws") ic = DshIcon::TerminalPrompt;
              else if (item.key == L"ssh_cfg") ic = DshIcon::SettingsGear;
              else if (auto it = add_plugin_menus->find(item.key); it != add_plugin_menus->end()) {
                plugin_ic = it->second.icon.empty() ? "plus" : it->second.icon;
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
            adp.onCommand = [ctrl, active_plugin_mode, active_drill_id, hdr_eval_ctx, add_plugin_menus](std::wstring k) {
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
          });
        }
      });
}

}  // namespace

// 渲染「展开其余 N 个会话 / 收起」无底色文本按钮（对齐原版 .sessionOverflowButton，供标准树与分类树复用）
void renderSessionOverflowButton(std::wstring_view label,
                                 float pad_left,
                                 std::function<void()> onClick) {
  auto hovered = el::ui::UseState(false);
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(28.f)
          .padding(pad_left, 0.f, 8.f, 0.f)
          .alignItems(el::Align::Center)
          .cursorShape(el::CursorShape::Hand),
      [hovered, cb = std::move(onClick)](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) {
          hovered.set(true);
          return false;
        }
        if (ev.type == el::EventType::PointerLeave) {
          hovered.set(false);
          return false;
        }
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (cb) cb();
          return true;
        }
        return false;
      },
      [&]() {
        el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
        mf.size = 12.f;
        el::ui::TextProps mp{label, el::Tk::kFontBase,
                             hovered.get() ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder};
        mp.fontSpec = &mf;
        el::ui::Text(mp);
      });
}

void renderSidebarWorkspaceTree(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                float scrollbar_opacity,
                                const std::shared_ptr<SidebarScrollHandoff>& handoff,
                                const std::shared_ptr<HoverCardGroupState>& shared_hc_group) {
  auto drag_state = el::ui::UseMemo<std::shared_ptr<SidebarDragState>>(
      1u, []() { return std::make_shared<SidebarDragState>(); });
  auto watermarks = el::ui::UseMemo<std::shared_ptr<std::unordered_map<std::string, size_t>>>(
      2u, []() { return std::make_shared<std::unordered_map<std::string, size_t>>(); });
  auto local_hc_group = el::ui::UseMemo<std::shared_ptr<HoverCardGroupState>>(
      3u, []() { return std::make_shared<HoverCardGroupState>(); });
  const auto& hc_group = shared_hc_group ? shared_hc_group : local_hc_group;
  auto flip = el::ui::UseMemo<std::shared_ptr<SidebarFlipTracker>>(
      4u, []() { return std::make_shared<SidebarFlipTracker>(); });
  auto scroll_node = el::ui::UseState<el::NodeRef>(el::NodeRef{});
  auto content_node = el::ui::UseState<el::NodeRef>(el::NodeRef{});
  auto last_scroll_y = el::ui::UseState<float>(0.f);
  auto wm_motion_key = el::ui::UseState<uint64_t>(0u);
  auto last_filter_mode = el::ui::UseState<int>(static_cast<int>(ctrl->sessionFilterMode()));
  if (last_filter_mode.peek() != static_cast<int>(ctrl->sessionFilterMode())) {
    last_filter_mode.mutate() = static_cast<int>(ctrl->sessionFilterMode());
    watermarks->clear();
  }
  // 拖拽自动滚屏期间指针即使静止也依据上一帧最新布局坐标刷新插入线目标
  if (drag_state->active) {
    drag_state->updateDropTarget(drag_state->pointer_y);
  }
  drag_state->beginFrame();
  if (!shared_hc_group) hc_group->beginFrame();

  // 更新滚动交接所需的视口滚动位置与溢出状态；滚动时立即收起当前悬浮卡片避免错位追随
  el::Rect scroll_viewport{};
  bool has_viewport = false;
  if (scroll_node.peek().valid() && content_node.peek().valid()) {
    el::Rect sr{}, cr{};
    if (el::nodeRect(scroll_node.peek(), &sr) && el::nodeRect(content_node.peek(), &cr)) {
      scroll_viewport = sr;
      has_viewport = true;
      const float cur_scroll_y = el::nodeScrollOffset(scroll_node.peek());
      if (std::fabs(cur_scroll_y - last_scroll_y.peek()) > 0.5f) {
        last_scroll_y.mutate() = cur_scroll_y;
        hc_group->closeActive();
      }
      if (handoff) {
        // 使用上一次布局生效时的 laid_out_nav_offset 与 sr.h 同帧求总溢出，杜绝快速滚轮下跨帧滞后膨胀
        const float combined_overflow = std::max(0.f, cr.h + handoff->laid_out_nav_offset - sr.h);
        handoff->list_scroll_ref = scroll_node.peek();
        handoff->list_scroll_y = cur_scroll_y;
        handoff->combined_overflow = combined_overflow;
        handoff->max_nav_offset = std::min(handoff->nav_height, combined_overflow);
        handoff->list_max_scroll_y = std::max(0.f, cr.h - sr.h);
        handoff->list_overflow = (combined_overflow > 1.f);
        handoff->list_measured = true;
        // 列表收缩导致上限低于当前收起偏移时主动触发下一帧回弹收敛，避免残留空白直到外部重绘
        if (handoff->nav_offset > handoff->max_nav_offset + 0.5f) {
          el::requestCompose();
        }
      }
    }
  }

  // 对齐原版 scroll-handoff.ts：拖拽排序靠近视口上下 48px 边缘带时自动平滑滚动列表
  if (drag_state->active && has_viewport && scroll_viewport.h > 40.f) {
    constexpr float kDragEdgePx = 48.f;
    const float band = std::min(kDragEdgePx, scroll_viewport.h * 0.5f);
    float vel_px_per_ms = 0.f;
    if (drag_state->pointer_y < scroll_viewport.y + band) {
      const float depth = std::clamp((scroll_viewport.y + band - drag_state->pointer_y) / band, 0.f, 1.f);
      vel_px_per_ms = -depth;
    } else if (drag_state->pointer_y > scroll_viewport.bottom() - band) {
      const float depth = std::clamp((drag_state->pointer_y - (scroll_viewport.bottom() - band)) / band, 0.f, 1.f);
      vel_px_per_ms = depth;
    }
    const double now_ms = el::animationNowMs();
    if (std::fabs(vel_px_per_ms) > 0.01f) {
      const double dt_ms = drag_state->last_auto_scroll_ms > 0.0
                               ? std::min(50.0, std::max(1.0, now_ms - drag_state->last_auto_scroll_ms))
                               : 16.0;
      drag_state->last_auto_scroll_ms = now_ms;
      const float step_px = vel_px_per_ms * static_cast<float>(dt_ms);
      if (handoff && handoff->scrollSplit(step_px)) {
        // 已由交接器驱动
      } else if (scroll_node.peek().valid()) {
        const float cur = el::nodeScrollOffset(scroll_node.peek());
        el::setScrollOffset(scroll_node.peek(), std::max(0.f, cur + step_px));
      }
      el::requestCompose();
    } else {
      drag_state->last_auto_scroll_ms = 0.0;
    }
  }

  const std::string active_plugin_mode = ctrl->activePluginGroupModeId();
  drag_state->cross_group_mode = false;
  drag_state->active_plugin_mode_id.clear();

  const std::string flip_reset_key =
      std::to_string(static_cast<int>(ctrl->sessionGroupMode())) + ":" +
      active_plugin_mode + ":" +
      ctrl->sidebarGroupView() + ":" +
      (ctrl->sidebarGroupNested() ? "1" : "0") + ":" +
      (active_plugin_mode.empty() ? std::string{} : ctrl->sidebarGroupDrillId(active_plugin_mode)) + ":" +
      std::to_string(static_cast<int>(ctrl->sessionOrderMode())) + ":" +
      std::to_string(static_cast<int>(ctrl->sessionFilterMode())) + ":" +
      (ctrl->sidebarFilter().empty() ? "0" : "1") + ":" +
      std::to_string(wm_motion_key.peek());
  flip->beginFrame(flip_reset_key, drag_state->active);

  renderWorkspaceSectionHeader(ctrl, pal, hc_group);

  const auto& sessions = ctrl->sessions();
  const auto& groups = ctrl->workspaceGroups();
  const std::wstring& filter = ctrl->sidebarFilter();
  const std::string& active_id = ctrl->activeSessionId();
  const std::string& reveal_id = ctrl->pendingRevealSessionId();
  const std::string active_ws_key = ctrl->activeWorkspaceUtf8().empty()
                                        ? std::string{}
                                        : normalizeWorkspacePathKey(ctrl->activeWorkspaceUtf8());
  const bool is_flat = active_plugin_mode.empty() && (ctrl->sessionGroupMode() == SessionGroupMode::Flat);

  el::ui::ScrollProps sp;
  sp.showBar = true;  // 始终由 barOpacity 驱动静默淡出，配合 Stable 槽位避免显隐引发行宽抖动
  sp.barOpacity = scrollbar_opacity;
  sp.gutter = el::ScrollbarGutter::Stable;

  // 捕获阶段监听列表区 PointerDown 以确保行节点消费点击后仍能激活 AnimatedRows 动画，同时跟踪指针归属驱动 HoverCardGroup
  el::EmitSpec list_wrap_spec;
  list_wrap_spec.kind = el::ComponentKind::Box;
  list_wrap_spec.layout = el::LayoutKind::Stack;
  list_wrap_spec.hitTestable = true;
  list_wrap_spec.capture = true;
  list_wrap_spec.onEvent = [hc_group, flip](el::Event& ev) {
    if (ev.type == el::EventType::PointerEnter) hc_group->enterList();
    else if (ev.type == el::EventType::PointerLeave) hc_group->leaveList();
    else if (ev.type == el::EventType::PointerDown) flip->arm();
    return false;
  };
  el::Emit(
      list_wrap_spec,
      el::Mod().fillMaxWidth().growWeight(1.f).clipContent(),
      [&]() {
        scroll_node.mutate() = el::ui::Scroll(sp, el::Mod().fillMaxSize(), [&]() {
          // 滚动条已由 Stable 槽位独立占宽，内层仅保留 2px 视觉呼吸间距
          content_node.mutate() = el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 0.f, 2.f, 20.f).gapSize(2.f), [&]() {
            if (ctrl->isLoadingSessions()) {
              flip->resetMotion();
              el::ui::Key(0x534B30u, [&]() { renderSearchSkeletonRow(pal.bg_hover); });
              el::ui::Key(0x534B31u, [&]() { renderSearchSkeletonRow(pal.bg_hover); });
              return;
            }

            // A) 搜索模式：严格遵循当前归档筛选模式，顶部优先展示匹配的分类快捷入口，下方为扁平化 2 行搜索结果
            if (!filter.empty()) {
              flip->resetMotion();
              renderSidebarSearchGroupShortcuts(ctrl, pal, filter);
              const SessionFilterMode fmode = ctrl->sessionFilterMode();
              std::vector<size_t> hits;
              for (size_t i = 0; i < sessions.size(); ++i) {
                const auto& row = sessions[i];
                if (compat::isHiddenChildOrigin(row.origin) || row.blank) continue;
                if (fmode == SessionFilterMode::Active && row.archived) continue;
                if (fmode == SessionFilterMode::Archived && !row.archived) continue;
                if (containsInsensitiveW(row.title, filter) ||
                    containsInsensitiveW(row.workspace_label, filter) ||
                    !row.search_snippet.empty()) {
                  hits.push_back(i);
                }
              }
              for (size_t idx : hits) {
                const auto& row = sessions[idx];
                const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == active_id);
                el::ui::Key(std::hash<std::string>{}("sr:" + row.id), [&]() {
                  renderSearchResultItemRow(ctrl, pal, row, selected);
                });
              }
              if (ctrl->isSidebarSearching()) {
                el::ui::Key(0x534B32u, [&]() { renderSearchSkeletonRow(pal.bg_hover); });
                if (hits.empty()) el::ui::Key(0x534B33u, [&]() { renderSearchSkeletonRow(pal.bg_hover); });
              } else if (hits.empty()) {
                el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 16.f), [&]() {
                  el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                  ef.size = 13.f;
                  el::ui::TextProps ep{ctrl->tr(L"无匹配会话", L"No matching sessions"),
                                       el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                  ep.fontSpec = &ef;
                  el::ui::Text(ep);
                });
              }
              return;
            }

            // B-0) 外部插件接管工作区分组模式（sidebar.workspace_groups）
            if (!active_plugin_mode.empty()) {
              renderSidebarPluginGroupedTree(ctrl, pal, active_plugin_mode, drag_state, hc_group, flip,
                                             watermarks, wm_motion_key, scroll_node, handoff);
              return;
            }

            // B) 常规列表：检查「仅显示已归档」与无会话空态（对齐原版 EmptySessions margin-top: 80px）
            size_t total_visible_sessions = 0;
            for (const auto& g : groups) total_visible_sessions += g.session_indices.size();

            const bool archived_only = (ctrl->sessionFilterMode() == SessionFilterMode::Archived);
            if ((archived_only && total_visible_sessions == 0) ||
                (!archived_only && (groups.empty() || (is_flat && total_visible_sessions == 0)))) {
              flip->resetMotion();
              el::ui::Column(
                  el::Mod().fillMaxWidth().padding(12.f, 80.f, 12.f, 24.f).gapSize(8.f).alignItems(el::Align::Center),
                  [&]() {
                    renderDshIcon(archived_only ? DshIcon::ArchiveBox : DshIcon::QueueChat, 24.f, pal.text_muted);
                    el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                    ef.size = 13.f;
                    el::ui::TextProps ep{
                        archived_only ? ctrl->tr(L"暂无已归档会话", L"No archived sessions yet")
                                      : ctrl->tr(L"暂无会话", L"No sessions yet"),
                        el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    ep.fontSpec = &ef;
                    el::ui::Text(ep);

                    if (archived_only) {
                      el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                      bf.size = 13.f;
                      bf.weight = 400;
                      el::ui::Row(
                          el::Mod().padding(4.f, 2.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                          [ctrl](el::Event& ev) {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              ctrl->setSessionFilterMode(SessionFilterMode::Active);
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            el::ui::TextProps bp{ctrl->tr(L"查看其他会话", L"View other sessions"),
                                                 el::Tk::kFontBase, el::Tk::kColorPrimary};
                            bp.fontSpec = &bf;
                            el::ui::Text(bp);
                          });
                    }
                  });
              return;
            }

            // C) 渲染单列表（Flat，无虚拟工作区头）或 工作区 / 工作区树分组
            if (is_flat) {
              if (!groups.empty()) {
                const auto& flat_grp = groups.front();
                float flat_slot_y = 0.f;
                for (size_t idx : flat_grp.session_indices) {
                  const auto& row = sessions[idx];
                  const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == active_id);
                  const float row_slot_y = flat_slot_y;
                  flat_slot_y += 34.f;
                  el::ui::Key(std::hash<std::string>{}(row.id), [&]() {
                    renderSessionListRow(ctrl, pal, row, flat_grp.key, selected, false, 0, drag_state,
                                         hc_group, flip, row_slot_y, scroll_node, handoff);
                  });
                }
              }
              flip->endFrame();
              return;
            }

            // 构建工作区树父子索引：对齐原版 renderGroup（工作区行 → 展开的子工作区 → 本工作区会话 → 展开其余按钮）
            std::unordered_map<std::string, std::string> group_parent_map;
            std::unordered_map<std::string, std::vector<size_t>> children_by_parent;
            std::vector<size_t> root_indices;
            group_parent_map.reserve(groups.size());
            for (size_t i = 0; i < groups.size(); ++i) {
              group_parent_map[groups[i].key] = groups[i].parent_key;
            }
            for (size_t i = 0; i < groups.size(); ++i) {
              std::string pk = groups[i].parent_key;
              while (!pk.empty() && !group_parent_map.contains(pk)) {
                pk.clear();
              }
              if (pk.empty()) root_indices.push_back(i);
              else children_by_parent[pk].push_back(i);
            }

            std::unordered_set<std::string> active_ws_ancestors;
            if (!active_ws_key.empty() && ctrl->activePage() == MainPage::Chat) {
              auto pit = group_parent_map.find(active_ws_key);
              while (pit != group_parent_map.end() && !pit->second.empty()) {
                active_ws_ancestors.insert(pit->second);
                pit = group_parent_map.find(pit->second);
              }
            }

            // 统一全局顺序槽位：折叠/展开直接走 AnimatedRows 风格 200ms 滑移 + 100ms 淡入（无手风琴裁剪）
            float global_slot_y = 0.f;
            auto renderTreeGroup = [&](auto&& self_fn, size_t g_idx, bool add_top_gap) -> void {
              const auto& group = groups[g_idx];
              if (add_top_gap) global_slot_y += 2.f;

              const bool contains_active =
                  (ctrl->activePage() == MainPage::Chat && !active_ws_key.empty() && group.key == active_ws_key);
              const bool is_active_ws =
                  (group.expanded && contains_active) || active_ws_ancestors.contains(group.key);

              // 计算该工作区的 +5 递增水位线（自动上限 50 条；搜索定位目标可突破上限）
              size_t baseline = kSessionWatermarkBase;
              for (size_t pos = kSessionWatermarkBase; pos < group.session_indices.size(); ++pos) {
                const auto& r = sessions[group.session_indices[pos]];
                const bool is_reveal = (!reveal_id.empty() && r.id == reveal_id);
                const bool attention =
                    (pos < kSessionWatermarkAutoMax) &&
                    ((r.id == active_id) || ctrl->isSessionRunningLive(r.id) ||
                     r.running_subagents > 0 || !r.pending_interaction.empty() ||
                     r.unread || r.failed);
                if (attention || is_reveal) baseline = std::max(baseline, pos + 1);
              }
              size_t stored_wm = kSessionWatermarkBase;
              if (auto wit = watermarks->find(group.key); wit != watermarks->end()) {
                stored_wm = wit->second;
              }
              // 对齐原版 WorkspaceBrowser.tsx raiseWatermarks：可见分组的水位线单调持久抬升，避免搜索定位超过 50 条或状态结束后次帧回折
              if (baseline > stored_wm) {
                (*watermarks)[group.key] = baseline;
                stored_wm = baseline;
              }
              const size_t effective_wm = std::max(baseline, stored_wm);
              const size_t visible_limit = std::min(effective_wm, group.session_indices.size());
              const size_t hidden_count = group.session_indices.size() - visible_limit;
              const bool has_overflow = (group.session_indices.size() > baseline);

              auto drop_group_watermarks = [watermarks, wm_motion_key, group_parent_map,
                                            root_key = group.key]() mutable {
                bool erased_any = false;
                for (auto it = watermarks->begin(); it != watermarks->end();) {
                  bool within = false;
                  std::string cur = it->first;
                  while (!cur.empty()) {
                    if (cur == root_key) {
                      within = true;
                      break;
                    }
                    auto pit = group_parent_map.find(cur);
                    if (pit == group_parent_map.end()) break;
                    cur = pit->second;
                  }
                  if (within) {
                    it = watermarks->erase(it);
                    erased_any = true;
                  } else {
                    ++it;
                  }
                }
                if (erased_any) {
                  wm_motion_key.mutate() = wm_motion_key.peek() + 1u;
                }
              };

              const float ws_slot_y = global_slot_y;
              global_slot_y += 34.f;
              el::ui::Key(std::hash<std::string>{}("ws:" + group.key), [&]() {
                // 工作区组间保留 4px 间距（外层 Column 已有 2px gap，此处补 2px 上内边距）
                el::Modifier grp_mod = el::Mod().fillMaxWidth().gapSize(2.f);
                if (add_top_gap) grp_mod.padding(0.f, 2.f, 0.f, 0.f);
                el::ui::Column(std::move(grp_mod), [&]() {
                  renderWorkspaceGroupRow(ctrl, pal, group, group.expanded, is_active_ws, drag_state,
                                          hc_group, flip, ws_slot_y, drop_group_watermarks);

                  if (group.expanded) {
                    // 1) 子工作区（排在父工作区自身会话之前，与原版 WorkspaceBrowser.tsx 一致）
                    if (auto cit = children_by_parent.find(group.key); cit != children_by_parent.end()) {
                      for (size_t ci = 0; ci < cit->second.size(); ++ci) {
                        self_fn(self_fn, cit->second[ci], ci > 0);
                      }
                    }

                    // 2) 当前工作区的可见会话行
                    for (size_t pos = 0; pos < visible_limit; ++pos) {
                      const size_t idx = group.session_indices[pos];
                      const auto& row = sessions[idx];
                      const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == active_id);
                      const float sess_slot_y = global_slot_y;
                      global_slot_y += 34.f;
                      el::ui::Key(std::hash<std::string>{}(row.id), [&]() {
                        renderSessionListRow(ctrl, pal, row, group.key, selected, true, group.depth,
                                             drag_state, hc_group, flip, sess_slot_y, scroll_node, handoff);
                      });
                    }

                    // 3) 展开其余 N 个会话 / 收起（悬停无底色块、仅文字变色）
                    if (has_overflow) {
                      global_slot_y += 30.f;
                      const float btn_pad_l = 30.f + static_cast<float>(group.depth) * 12.f;
                      const std::wstring lbl =
                          (hidden_count > 0)
                              ? (ctrl->isEnglish()
                                     ? (L"Show " + std::to_wstring(hidden_count) + L" more sessions")
                                     : (L"展开其余 " + std::to_wstring(hidden_count) + L" 个会话"))
                              : std::wstring(ctrl->tr(L"收起", L"Show less"));
                      el::ui::Key(std::hash<std::string>{}("ovf:" + group.key), [&]() {
                        renderSessionOverflowButton(
                            lbl, btn_pad_l,
                            [watermarks, wm_motion_key, key = group.key, visible_limit, hidden_count]() mutable {
                              if (hidden_count == 0) {
                                watermarks->erase(key);
                              } else if (hidden_count <= kSessionWatermarkBase) {
                                (*watermarks)[key] = std::numeric_limits<size_t>::max();
                              } else {
                                (*watermarks)[key] = visible_limit + kSessionWatermarkBase;
                              }
                              wm_motion_key.mutate() = wm_motion_key.peek() + 1u;
                              el::requestCompose();
                            });
                      });
                    }
                  }
                });
              });
            };

            for (size_t ri = 0; ri < root_indices.size(); ++ri) {
              renderTreeGroup(renderTreeGroup, root_indices[ri], ri > 0);
            }
            flip->endFrame();
          });
        });

        // 底部 24px 渐隐遮罩：直接用不可命中的 PaintBox 绘制，绝不遮挡下方工作区/会话列表的鼠标事件
        el::ui::PaintBoxProps fade_pb;
        fade_pb.paint = [top_c = pal.bg_sidebar.withAlpha(0.f), bot_c = pal.bg_sidebar](
                            el::Canvas& cv, const el::Rect& r) {
          constexpr float kFadeH = 24.f;
          if (r.w <= 0.f || r.h <= 0.f) return;
          const float h = std::min(kFadeH, r.h);
          const el::Rect fr{r.x, r.bottom() - h, r.w, h};
          cv.fillRectGradient(fr, el::LinearGradient::vertical(fr, top_c, bot_c));
        };
        el::ui::PaintBox(fade_pb, el::Mod().fillMaxSize());
      });

  // 仅未由外层共享时在此帧末回收菜单锁（共享时由 renderSidebar 统一收尾）
  if (!shared_hc_group) hc_group->endFrame();

  // 拖拽工作区/会话时渲染跟手半透明幽灵预览卡片
  renderSidebarDragPreviewOverlay(drag_state, pal);
}

}  // namespace dsh::ui
