#include "ui/views/shell/sidebar_internal.h"

#include "base/utf.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/state/session_log_ops.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

constexpr size_t kCatSessionWatermarkBase = 5;
constexpr size_t kCatSessionWatermarkAutoMax = 50;
constexpr std::string_view kUnassignedGroupId = "__unassigned__";

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

bool evalMenuAtom(std::string_view raw, const PluginMenuEvalCtx& ctx) {
  std::string t = trimAscii(raw);
  if (t.empty()) return true;
  bool neg = false;
  while (!t.empty() && t.front() == '!') {
    neg = !neg;
    t = trimAscii(std::string_view(t).substr(1));
  }
  bool val = true;
  if (t == "has_groups") val = ctx.has_groups;
  else if (t == "in_group_mode") val = ctx.in_group_mode;
  else if (t == "in_drill_mode") val = ctx.in_drill_mode;
  else if (t == "is_assigned") val = ctx.is_assigned;
  else if (t == "is_remote") val = ctx.is_remote;
  else if (t == "is_archived") val = ctx.is_archived;
  else if (t == "is_pinned") val = ctx.is_pinned;
  else if (t == "is_running") val = ctx.is_running;
  else if (t == "true") val = true;
  else if (t == "false") val = false;
  return neg ? !val : val;
}

bool isStrictParentPathLocal(const std::string& parent, const std::string& child) {
  if (parent.empty() || parent == "__ungrouped__" || child.size() <= parent.size()) return false;
  if (!child.starts_with(parent)) return false;
  return child[parent.size()] == '/';
}

// 单个分类桶的聚合视图数据（供 Tree 与 Drill 共用）
struct CategoryBucket {
  plugin::SidebarGroupItem meta;
  el::Color color = el::Color(0xFF000000u | kPluginUnassignedRgb);
  bool is_unassigned = false;
  std::vector<size_t> ws_indices;  // 指向 ctrl->workspaceGroups() 的下标
  int pending_count = 0;
  int failed_count = 0;
  int running_count = 0;
  int unread_count = 0;
  size_t session_count = 0;
};

// 聚合单个分类桶内全部工作区的会话实时状态，供折叠分类头与 Drill 顶层卡展示红/黄/灰/绿小圆点
void computeBucketStatus(const std::shared_ptr<AppController>& ctrl,
                         const std::vector<WorkspaceGroup>& groups,
                         const std::vector<SessionListRow>& sessions,
                         CategoryBucket& bucket) {
  for (size_t wi : bucket.ws_indices) {
    const auto& ws = groups[wi];
    bucket.session_count += ws.session_indices.size();
    for (size_t si : ws.session_indices) {
      const auto& r = sessions[si];
      if (r.archived) continue;
      const ResolvedSessionStatus st = resolveSessionStatus(ctrl, r);
      if (st.dot == SessionDotState::Warning) ++bucket.pending_count;
      else if (st.dot == SessionDotState::Error) ++bucket.failed_count;
      else if (st.dot == SessionDotState::Ongoing) ++bucket.running_count;
      else if (st.dot == SessionDotState::Done) ++bucket.unread_count;
    }
  }
}

void renderBucketStatusDot(const DshPalette& pal, const CategoryBucket& b) {
  if (b.pending_count > 0) {
    renderStateDot(SessionDotState::Warning, pal.warning, 12.f);
  } else if (b.failed_count > 0) {
    renderStateDot(SessionDotState::Error, pal.danger, 12.f);
  } else if (b.running_count > 0) {
    renderStateDot(SessionDotState::Ongoing, pal.text_tertiary, 12.f);
  } else if (b.unread_count > 0) {
    renderStateDot(SessionDotState::Done, pal.done_dot, 12.f);
  }
}

void renderCountBadge(const DshPalette& pal, size_t count) {
  const std::wstring txt = std::to_wstring(count);
  el::ui::Box(
      el::Mod()
          .minSize(18.f, 16.f)
          .padding(5.f, 0.f)
          .background(pal.bg_hover)
          .radius(8.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
        cf.size = 11.f;
        cf.weight = 500;
        el::ui::TextProps cp{txt, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        cp.fontSpec = &cf;
        cp.maxLines = 1;
        el::ui::Text(cp);
      });
}

// 渲染桶内工作区列表：严格在单桶内执行目录树嵌套，绝不跨分类桶穿透
void renderBucketWorkspaces(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const CategoryBucket& bucket,
    int base_depth,
    bool nested_enabled,
    const std::shared_ptr<SidebarDragState>& drag,
    const std::shared_ptr<HoverCardGroupState>& hc_group,
    const std::shared_ptr<SidebarFlipTracker>& flip,
    const std::shared_ptr<std::unordered_map<std::string, size_t>>& watermarks,
    el::State<uint64_t> wm_motion_key,
    el::State<el::NodeRef> scroll_node,
    const std::shared_ptr<SidebarScrollHandoff>& handoff,
    float& global_slot_y) {
  const auto& sessions = ctrl->sessions();
  const auto& all_groups = ctrl->workspaceGroups();
  const std::string& active_id = ctrl->activeSessionId();
  const std::string& reveal_id = ctrl->pendingRevealSessionId();
  const std::string active_ws_key = ctrl->activeWorkspaceUtf8().empty()
                                        ? std::string{}
                                        : normalizeWorkspacePathKey(ctrl->activeWorkspaceUtf8());

  if (bucket.ws_indices.empty()) {
    global_slot_y += 28.f;
    el::ui::Box(el::Mod().fillMaxWidth().padding(base_depth > 0 ? 28.f : 12.f, 6.f, 12.f, 6.f), [&]() {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{ctrl->tr(L"暂无工作区，可拖入工作区或点 + 添加",
                                    L"No workspaces — drag one here or click +"),
                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      ep.fontSpec = &ef;
      el::ui::Text(ep);
    });
    return;
  }

  // 构建仅限当前桶内的局部工作区父子映射
  std::vector<WorkspaceGroup> local_ws;
  local_ws.reserve(bucket.ws_indices.size());
  for (size_t wi : bucket.ws_indices) {
    WorkspaceGroup copy = all_groups[wi];
    copy.parent_key.clear();
    copy.depth = base_depth;
    local_ws.push_back(std::move(copy));
  }

  std::unordered_map<std::string, std::string> local_parent_map;
  std::unordered_map<std::string, std::vector<size_t>> local_children;
  std::vector<size_t> local_roots;
  if (nested_enabled && local_ws.size() > 1) {
    for (size_t i = 0; i < local_ws.size(); ++i) {
      size_t best_p = std::string::npos;
      size_t best_len = 0;
      for (size_t j = 0; j < local_ws.size(); ++j) {
        if (i == j) continue;
        if (isStrictParentPathLocal(local_ws[j].key, local_ws[i].key) && local_ws[j].key.size() > best_len) {
          best_p = j;
          best_len = local_ws[j].key.size();
        }
      }
      if (best_p != std::string::npos) {
        local_ws[i].parent_key = local_ws[best_p].key;
        local_parent_map[local_ws[i].key] = local_ws[best_p].key;
        local_children[local_ws[best_p].key].push_back(i);
      } else {
        local_roots.push_back(i);
      }
    }
  } else {
    for (size_t i = 0; i < local_ws.size(); ++i) local_roots.push_back(i);
  }

  std::unordered_set<std::string> active_ancestors;
  if (!active_ws_key.empty() && ctrl->activePage() == MainPage::Chat) {
    auto pit = local_parent_map.find(active_ws_key);
    while (pit != local_parent_map.end() && !pit->second.empty()) {
      active_ancestors.insert(pit->second);
      pit = local_parent_map.find(pit->second);
    }
  }

  const std::string bucket_gid = bucket.is_unassigned ? std::string{} : bucket.meta.id;

  auto renderLocalWs = [&](auto&& self_fn, size_t idx, int rel_depth, bool add_top_gap) -> void {
    WorkspaceGroup& group = local_ws[idx];
    group.depth = base_depth + rel_depth;
    if (add_top_gap) global_slot_y += 2.f;

    const bool contains_active =
        (ctrl->activePage() == MainPage::Chat && !active_ws_key.empty() && group.key == active_ws_key);
    const bool is_active_ws = (group.expanded && contains_active) || active_ancestors.contains(group.key);

    size_t baseline = kCatSessionWatermarkBase;
    for (size_t pos = kCatSessionWatermarkBase; pos < group.session_indices.size(); ++pos) {
      const auto& r = sessions[group.session_indices[pos]];
      const bool is_reveal = (!reveal_id.empty() && r.id == reveal_id);
      const bool attention =
          (pos < kCatSessionWatermarkAutoMax) &&
          ((r.id == active_id) || ctrl->isSessionRunningLive(r.id) ||
           r.running_subagents > 0 || !r.pending_interaction.empty() || r.unread || r.failed);
      if (attention || is_reveal) baseline = std::max(baseline, pos + 1);
    }
    size_t stored_wm = kCatSessionWatermarkBase;
    if (auto wit = watermarks->find(group.key); wit != watermarks->end()) stored_wm = wit->second;
    if (baseline > stored_wm) {
      (*watermarks)[group.key] = baseline;
      stored_wm = baseline;
    }
    const size_t visible_limit = std::min(std::max(baseline, stored_wm), group.session_indices.size());
    const size_t hidden_count = group.session_indices.size() - visible_limit;
    const bool has_overflow = (group.session_indices.size() > baseline);

    auto drop_wm = [watermarks, wm_motion_key, key = group.key]() mutable {
      if (watermarks->erase(key) > 0) {
        wm_motion_key.mutate() = wm_motion_key.peek() + 1u;
      }
    };

    const float ws_slot_y = global_slot_y;
    global_slot_y += 34.f;
    el::ui::Key(std::hash<std::string>{}("cws:" + bucket.meta.id + ":" + group.key), [&]() {
      el::Modifier grp_mod = el::Mod().fillMaxWidth().gapSize(2.f);
      if (add_top_gap) grp_mod.padding(0.f, 2.f, 0.f, 0.f);
      el::ui::Column(std::move(grp_mod), [&]() {
        renderWorkspaceGroupRow(ctrl, pal, group, group.expanded, is_active_ws, drag, hc_group, flip,
                                ws_slot_y, drop_wm, bucket_gid);
        if (group.expanded) {
          if (auto cit = local_children.find(group.key); cit != local_children.end()) {
            for (size_t ci = 0; ci < cit->second.size(); ++ci) {
              self_fn(self_fn, cit->second[ci], rel_depth + 1, ci > 0);
            }
          }
          for (size_t pos = 0; pos < visible_limit; ++pos) {
            const auto& row = sessions[group.session_indices[pos]];
            const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == active_id);
            const float sess_slot_y = global_slot_y;
            global_slot_y += 34.f;
            el::ui::Key(std::hash<std::string>{}(row.id), [&]() {
              renderSessionListRow(ctrl, pal, row, group.key, selected, true, group.depth, drag,
                                   hc_group, flip, sess_slot_y, scroll_node, handoff);
            });
          }
          if (has_overflow) {
            global_slot_y += 30.f;
            const float btn_pad_l = 30.f + static_cast<float>(group.depth) * 12.f;
            const std::wstring lbl =
                (hidden_count > 0)
                    ? (ctrl->isEnglish()
                           ? (L"Show " + std::to_wstring(hidden_count) + L" more sessions")
                           : (L"展开其余 " + std::to_wstring(hidden_count) + L" 个会话"))
                    : std::wstring(ctrl->tr(L"收起", L"Show less"));
            el::ui::Key(std::hash<std::string>{}("covf:" + group.key), [&]() {
              renderSessionOverflowButton(
                  lbl, btn_pad_l,
                  [watermarks, wm_motion_key, key = group.key, visible_limit, hidden_count]() mutable {
                    if (hidden_count == 0) watermarks->erase(key);
                    else if (hidden_count <= kCatSessionWatermarkBase) (*watermarks)[key] = std::numeric_limits<size_t>::max();
                    else (*watermarks)[key] = visible_limit + kCatSessionWatermarkBase;
                    wm_motion_key.mutate() = wm_motion_key.peek() + 1u;
                    el::requestCompose();
                  });
            });
          }
        }
      });
    });
  };

  for (size_t ri = 0; ri < local_roots.size(); ++ri) {
    renderLocalWs(renderLocalWs, local_roots[ri], 0, ri > 0);
  }
}

// 构建分组右键 / ... 菜单，并统一派发到外部插件或宿主新建工作区动作
std::vector<SidebarMenuSpec> buildCategoryMenuSpecs(const std::shared_ptr<AppController>& ctrl,
                                                    const CategoryBucket& bucket) {
  std::vector<SidebarMenuSpec> specs;
  if (bucket.is_unassigned) return specs;
  if (bucket.meta.renamable) {
    specs.push_back({L"edit", std::wstring(ctrl->tr(L"编辑分类…", L"Edit category…")), DshIcon::EditPen});
  }
  specs.push_back({L"pin",
                   bucket.meta.pinned ? std::wstring(ctrl->tr(L"取消置顶", L"Unpin category"))
                                      : std::wstring(ctrl->tr(L"置顶分类", L"Pin category")),
                   bucket.meta.pinned ? DshIcon::PinFilled : DshIcon::PinOutline});
  specs.push_back({L"add_local", std::wstring(ctrl->tr(L"添加本地工作区…", L"Add local workspace…")),
                   DshIcon::FolderPlus, true});
  specs.push_back({L"add_ssh", std::wstring(ctrl->tr(L"连接远程 SSH 工作区…", L"Connect SSH workspace…")),
                   DshIcon::TerminalPrompt});
  if (bucket.meta.deletable) {
    specs.push_back({L"delete", std::wstring(ctrl->tr(L"删除分类", L"Delete category")),
                     DshIcon::Trash, true, true});
  }
  return specs;
}

void runCategoryMenuCommand(const std::shared_ptr<AppController>& ctrl,
                            const plugin::SidebarGroupModeSnapshot& snap,
                            const CategoryBucket& bucket,
                            const std::wstring& cmd) {
  if (cmd == L"edit") {
    ctrl->uiPluginHost().dispatchSlotAction(snap.plugin_id, "sidebar.workspace_groups", "edit_group",
                                            {{"modeId", snap.mode_id}, {"groupId", bucket.meta.id}});
  } else if (cmd == L"pin") {
    ctrl->uiPluginHost().dispatchSlotAction(snap.plugin_id, "sidebar.workspace_groups",
                                            bucket.meta.pinned ? "unpin_group" : "pin_group",
                                            {{"modeId", snap.mode_id}, {"groupId", bucket.meta.id}});
  } else if (cmd == L"add_local") {
    (void)ctrl->pickAndAddWorkspaceFolderForGroup(snap.full_mode_id, bucket.meta.id);
  } else if (cmd == L"add_ssh") {
    ctrl->openSshWorkspaceModalForGroup(snap.full_mode_id, bucket.meta.id);
  } else if (cmd == L"delete") {
    ctrl->uiPluginHost().dispatchSlotAction(snap.plugin_id, "sidebar.workspace_groups", "delete_group",
                                            {{"modeId", snap.mode_id}, {"groupId", bucket.meta.id}});
  }
}

// 提交分类头拖拽排序（按置顶/非置顶分区内重排，并立即应用乐观投影 + actionSeq）
void commitCategoryReorder(const std::shared_ptr<AppController>& ctrl,
                           const plugin::SidebarGroupModeSnapshot& snap,
                           const std::string& src_id,
                           const std::string& dst_id,
                           bool after) {
  if (src_id.empty() || dst_id.empty() || src_id == dst_id) return;
  std::vector<std::string> ids;
  ids.reserve(snap.groups.size());
  for (const auto& g : snap.groups) ids.push_back(g.id);
  auto sit = std::find(ids.begin(), ids.end(), src_id);
  if (sit == ids.end()) return;
  ids.erase(sit);
  auto dit = std::find(ids.begin(), ids.end(), dst_id);
  if (dit == ids.end()) return;
  if (after) ++dit;
  ids.insert(dit, src_id);

  auto store = ctrl->uiPluginHost().uiContributions();
  uint64_t seq = 0;
  if (store) {
    seq = store->nextActionSeq();
    store->applyOptimisticReorder(snap.full_mode_id, ids, seq);
  }
  ctrl->uiPluginHost().dispatchSlotAction(snap.plugin_id, "sidebar.workspace_groups", "reorder_groups",
                                          {{"modeId", snap.mode_id},
                                           {"actionSeq", seq},
                                           {"orderedGroupIds", ids}});
  el::requestCompose();
}

// 渲染单个分类标题行（供 Tree 展开/折叠头与 Drill 顶层入口卡共用）
void renderCategoryHeaderRow(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const plugin::SidebarGroupModeSnapshot& snap,
                             const CategoryBucket& bucket,
                             bool drill_card,
                             bool expanded,
                             const std::shared_ptr<SidebarDragState>& drag,
                             const std::shared_ptr<HoverCardGroupState>& hc_group,
                             std::function<void()> on_primary_click) {
  auto hovered = el::ui::UseState(false);
  auto ctx_open = el::ui::UseState(false);
  auto dd_open = el::ui::UseState(false);
  const std::string cid = bucket.meta.id;
  if (ctx_open.get()) hc_group->keepMenuAlive("cat-ctx:" + cid);
  if (dd_open.get()) hc_group->keepMenuAlive("cat-dd:" + cid);
  const bool menu_open = ctx_open.get() || dd_open.get();
  const bool is_hover = hovered.get() || menu_open;
  const bool can_manage = !bucket.is_unassigned;
  const bool can_drag = can_manage && snap.supports_reorder && bucket.meta.draggable;

  const auto specs = buildCategoryMenuSpecs(ctrl, bucket);
  std::vector<el::ui::ContextMenuItem> ctx_items;
  fillDropdownAndContextItems(specs, nullptr, &ctx_items);

  el::ui::ContextMenuProps cmp;
  cmp.items = &ctx_items;
  cmp.minWidth = 188.f;
  cmp.disabled = specs.empty();
  cmp.onVisibleChange = [ctx_open, hc_group, mid = "cat-ctx:" + cid](bool open) mutable {
    ctx_open.set(open);
    hc_group->setMenuOpen(mid, open);
  };
  cmp.itemSlot = [pal, specs](const el::ui::ContextMenuItem& item) {
    renderSidebarMenuItemRow(pal, specs, item.key, item.label, item.danger, item.disabled);
  };
  cmp.onCommand = [ctrl, snap, bucket](std::wstring cmd) { runCategoryMenuCommand(ctrl, snap, bucket, cmd); };

  const bool show_cat_drop_before = (drag->active && drag->kind == SidebarDragState::Kind::Category &&
                                     drag->drop_target_id == cid && !drag->drop_after);
  const bool show_cat_drop_after = (drag->active && drag->kind == SidebarDragState::Kind::Category &&
                                    drag->drop_target_id == cid && drag->drop_after);
  const bool ws_drop_highlight = (drag->active && drag->kind == SidebarDragState::Kind::Workspace &&
                                  drag->cross_group_mode && drag->drop_target_id.empty() &&
                                  drag->drop_group_id == cid);

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    if (show_cat_drop_before) renderDropInsertionMarker(pal.accent);

    el::ui::ContextMenu(
        cmp,
        [&]() {
          el::Color bg = ws_drop_highlight ? pal.accent.withAlpha(0.14f)
                                           : (is_hover ? pal.bg_hover : el::Color(0u));
          el::Modifier mod = el::Mod()
                                 .fillMaxWidth()
                                 .fixedHeight(drill_card ? 36.f : 32.f)
                                 .background(bg)
                                 .radius(12.f)
                                 .padding(9.f, 0.f, 6.f, 0.f)
                                 .gapSize(6.f)
                                 .alignItems(el::Align::Center)
                                 .cursorShape(el::CursorShape::Hand);
          if (ws_drop_highlight) mod.border(pal.accent, 1.5f);

          const std::wstring title_w = utf::utf8ToWide(bucket.meta.label);
          const el::NodeRef row_ref = el::ui::Row(
              std::move(mod),
              [ctrl, snap, cid, title_w, pinned = bucket.meta.pinned, can_drag, hovered, drag,
               on_click = std::move(on_primary_click)](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerEnter) {
                  hovered.set(true);
                  return false;
                }
                if (ev.type == el::EventType::PointerLeave) {
                  hovered.set(false);
                  return false;
                }
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  if (can_drag) {
                    drag->kind = SidebarDragState::Kind::Category;
                    drag->active = false;
                    drag->drag_id = cid;
                    drag->drag_pinned = pinned;
                    drag->start_y = ev.windowPos.y;
                    drag->pointer_x = ev.windowPos.x;
                    drag->pointer_y = ev.windowPos.y;
                    drag->preview_title = title_w;
                    drag->preview_icon = DshIcon::FolderClosed;
                  }
                  return true;
                }
                if (ev.type == el::EventType::PointerMove) {
                  if (drag->kind == SidebarDragState::Kind::Category && drag->drag_id == cid) {
                    drag->pointer_x = ev.windowPos.x;
                    drag->pointer_y = ev.windowPos.y;
                    if (!drag->active && std::abs(ev.windowPos.y - drag->start_y) > 5.f) {
                      drag->active = true;
                      drag->updateDropTarget(ev.windowPos.y);
                      el::requestCompose();
                    } else if (drag->active) {
                      drag->updateDropTarget(ev.windowPos.y);
                      el::requestCompose();
                    }
                  }
                  return false;
                }
                if (ev.type == el::EventType::PointerUp) {
                  if (ev.button != 0) {
                    if (drag->kind == SidebarDragState::Kind::Category && drag->drag_id == cid) {
                      drag->reset();
                      el::requestCompose();
                      return true;
                    }
                    return false;
                  }
                  if (drag->kind == SidebarDragState::Kind::Category && drag->drag_id == cid) {
                    const bool was_drag = drag->active;
                    const std::string src = drag->drag_id;
                    const std::string dst = drag->drop_target_id;
                    const bool after = drag->drop_after;
                    drag->reset();
                    if (was_drag) {
                      if (!dst.empty() && src != dst) commitCategoryReorder(ctrl, snap, src, dst, after);
                      else el::requestCompose();
                      return true;
                    }
                  }
                  if (ev.bounds.contains(ev.windowPos) && on_click) on_click();
                  return true;
                }
                return false;
              },
              [&]() {
                if (!drill_card) {
                  el::ui::Box(
                      el::Mod().fixedWidth(12.f).fixedHeight(16.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                      [&]() { renderTriangleChevron(expanded, 8.5f, pal.text_muted); });
                }

                // 分类彩色语义图标 / 未分类中性圆点
                el::ui::Box(
                    el::Mod().fixedWidth(16.f).fixedHeight(16.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                    [&]() {
                      if (bucket.is_unassigned) {
                        el::ui::Box(el::Mod().fixedWidth(8.f).fixedHeight(8.f).background(bucket.color).radius(4.f));
                      } else {
                        renderPluginSemanticIcon(bucket.meta.icon.empty() ? "grid" : bucket.meta.icon, 14.f, bucket.color);
                      }
                    });

                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 13.5f;
                tf.weight = 500;
                el::ui::TextProps tp{title_w, el::Tk::kFontBase,
                                     bucket.is_unassigned ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                tp.maxLines = 1;
                tp.ellipsis = true;
                el::ui::Text(tp, el::Mod().growWeight(1.f));

                if (bucket.meta.pinned && !is_hover) {
                  renderDshIcon(DshIcon::PinFilled, 12.f, pal.text_muted);
                }

                if (!is_hover || !can_manage) {
                  // 折叠态或进入式顶层卡展示实时状态聚合点 + 工作区计数胶囊
                  if (drill_card || !expanded) renderBucketStatusDot(pal, bucket);
                  renderCountBadge(pal, bucket.ws_indices.size());
                  if (drill_card) {
                    renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_muted);
                  }
                } else {
                  el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    std::vector<el::ui::DropdownItem> d_items;
                    fillDropdownAndContextItems(specs, &d_items, nullptr);
                    el::ui::DropdownProps dp;
                    dp.items = &d_items;
                    dp.placement = el::Placement::BelowEnd;
                    dp.minWidth = 188.f;
                    dp.onVisibleChange = [dd_open, hc_group, mid = "cat-dd:" + cid](bool open) mutable {
                      dd_open.set(open);
                      hc_group->setMenuOpen(mid, open);
                    };
                    dp.itemSlot = [pal, specs](const el::ui::DropdownItem& item) {
                      renderSidebarMenuItemRow(pal, specs, item.key, item.label, item.danger, item.disabled);
                    };
                    dp.onCommand = [ctrl, snap, bucket](std::wstring cmd) { runCategoryMenuCommand(ctrl, snap, bucket, cmd); };
                    el::ui::Dropdown(dp, [&]() {
                      renderRowInlineIconBtn(22.f, DshIcon::MoreHorizontal, 14.f,
                                             pal.text_tertiary, pal.text_primary, nullptr);
                    });

                    renderDshTooltip(
                        ctrl->tr(L"向此分类添加工作区", L"Add workspace to category"),
                        el::Placement::BelowEnd,
                        [&]() {
                          renderRowInlineIconBtn(22.f, DshIcon::FolderPlus, 14.f,
                                                 pal.text_tertiary, pal.text_primary,
                                                 [ctrl, mode = snap.full_mode_id, gid = cid]() {
                                                   (void)ctrl->pickAndAddWorkspaceFolderForGroup(mode, gid);
                                                 });
                        },
                        {}, 450, menu_open || hc_group->hasOpenMenu());
                  });
                }
              });

          drag->registerRow(SidebarDragState::Kind::Category, cid, {}, {},
                            bucket.meta.pinned, can_drag, row_ref, cid);
        },
        el::Mod().fillMaxWidth());

    if (show_cat_drop_after) renderDropInsertionMarker(pal.accent);
  });
}

}  // namespace

// 0ms 本地 when 条件表达式求值器（支持 ||、&&、! 与预置侧栏/工作区/会话布尔变量）
bool evalPluginMenuWhen(std::string_view expr, const PluginMenuEvalCtx& ctx) {
  const std::string trimmed = trimAscii(expr);
  if (trimmed.empty()) return true;

  size_t pos = 0;
  while (pos <= trimmed.size()) {
    const size_t or_pos = trimmed.find("||", pos);
    const std::string_view or_part = (or_pos == std::string::npos)
                                         ? std::string_view(trimmed).substr(pos)
                                         : std::string_view(trimmed).substr(pos, or_pos - pos);
    bool and_ok = true;
    size_t apos = 0;
    while (apos <= or_part.size()) {
      const size_t and_pos = or_part.find("&&", apos);
      const std::string_view atom = (and_pos == std::string_view::npos)
                                        ? or_part.substr(apos)
                                        : or_part.substr(apos, and_pos - apos);
      if (!evalMenuAtom(atom, ctx)) {
        and_ok = false;
        break;
      }
      if (and_pos == std::string_view::npos) break;
      apos = and_pos + 2;
    }
    if (and_ok) return true;
    if (or_pos == std::string::npos) break;
    pos = or_pos + 2;
  }
  return false;
}

// 搜索模式下的分类快捷入口：当搜索词命中分类名称时在顶部展示可点击胶囊，点击后退出搜索并定位到该分类
void renderSidebarSearchGroupShortcuts(const std::shared_ptr<AppController>& ctrl,
                                       const DshPalette& pal,
                                       std::wstring_view filter) {
  if (filter.empty()) return;
  const std::string mode_id = ctrl->activePluginGroupModeId();
  if (mode_id.empty()) return;
  auto store = ctrl->uiPluginHost().uiContributions();
  if (!store) return;
  auto snap = store->findSidebarGroupMode(mode_id);
  if (!snap.has_value() || snap->groups.empty()) return;

  const auto color_map = resolveGroupColorMap(snap->groups);
  std::vector<const plugin::SidebarGroupItem*> hits;
  for (const auto& g : snap->groups) {
    if (containsInsensitiveW(utf::utf8ToWide(g.label), filter)) {
      hits.push_back(&g);
      if (hits.size() >= 6) break;
    }
  }
  if (hits.empty()) return;

  el::ui::Column(el::Mod().fillMaxWidth().padding(4.f, 2.f, 4.f, 6.f).gapSize(4.f), [&]() {
    el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
    hf.size = 11.5f;
    hf.weight = 500;
    el::ui::TextProps hp{ctrl->tr(L"匹配的分类", L"Matching categories"), el::Tk::kFontBase,
                         el::Tk::kColorTextPlaceholder};
    hp.fontSpec = &hf;
    el::ui::Text(hp, el::Mod().padding(6.f, 0.f));

    for (const auto* g : hits) {
      const el::Color col = color_map.contains(g->id) ? color_map.at(g->id) : pal.accent;
      el::ui::Key(std::hash<std::string>{}("sgc:" + g->id), [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(30.f)
                .padding(8.f, 0.f)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            el::Color(0u), pal.bg_hover, 10.f, el::Color(0u), 0.f,
            [ctrl, mode_id, gid = g->id, drill = (ctrl->sidebarGroupView() == "drill" && snap->supports_drill)](
                el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->setSidebarSearchOpen(false);
                if (drill) ctrl->setSidebarGroupDrillId(mode_id, gid);
                else ctrl->setSidebarGroupCollapsed(mode_id, gid, false);
                return true;
              }
              return false;
            },
            [&]() {
              renderPluginSemanticIcon(g->icon.empty() ? "grid" : g->icon, 13.5f, col);
              const std::wstring glbl_w = utf::utf8ToWide(g->label);
              el::FontSpec gf = el::Tok::font(el::Tk::kFontBase);
              gf.size = 13.f;
              gf.weight = 500;
              el::ui::TextProps gp{glbl_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              gp.fontSpec = &gf;
              gp.maxLines = 1;
              gp.ellipsis = true;
              el::ui::Text(gp, el::Mod().growWeight(1.f));
              renderDshIcon(DshIcon::ChevronRight, 12.f, pal.text_muted);
            });
      });
    }
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
  });
}

// 渲染外部插件贡献的侧边栏工作区分组视图（支持树形展开模式、进入式钻取模式、桶内嵌套与跨组拖拽）
void renderSidebarPluginGroupedTree(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const std::string& full_mode_id,
    const std::shared_ptr<SidebarDragState>& drag,
    const std::shared_ptr<HoverCardGroupState>& hc_group,
    const std::shared_ptr<SidebarFlipTracker>& flip,
    const std::shared_ptr<std::unordered_map<std::string, size_t>>& watermarks,
    el::State<uint64_t> wm_motion_key,
    el::State<el::NodeRef> scroll_node,
    const std::shared_ptr<SidebarScrollHandoff>& handoff) {
  auto store = ctrl->uiPluginHost().uiContributions();
  if (!store) return;
  auto snap_opt = store->findSidebarGroupMode(full_mode_id);
  if (!snap_opt.has_value()) return;
  const auto& snap = *snap_opt;

  auto last_followed_sid = el::ui::UseState<std::string>(std::string{});

  drag->cross_group_mode = snap.supports_assign;
  drag->active_plugin_mode_id = full_mode_id;

  const auto& sessions = ctrl->sessions();
  const auto& groups = ctrl->workspaceGroups();
  const bool archived_only = (ctrl->sessionFilterMode() == SessionFilterMode::Archived);
  const bool nested_enabled = ctrl->sidebarGroupNested() && snap.supports_nested_tree;
  const bool is_drill = (ctrl->sidebarGroupView() == "drill" && snap.supports_drill);
  const auto color_map = resolveGroupColorMap(snap.groups);

  // 1) 构建各分类桶 + 隐式尾部「未分类」桶，并分离散落会话组 "__ungrouped__"
  std::vector<CategoryBucket> buckets;
  buckets.reserve(snap.groups.size() + 1);
  std::unordered_map<std::string, size_t> bucket_idx_by_id;
  for (const auto& g : snap.groups) {
    CategoryBucket b;
    b.meta = g;
    b.color = color_map.contains(g.id) ? color_map.at(g.id) : pal.accent;
    bucket_idx_by_id[g.id] = buckets.size();
    buckets.push_back(std::move(b));
  }

  CategoryBucket unassigned;
  unassigned.meta.id = std::string(kUnassignedGroupId);
  unassigned.meta.label = ctrl->isEnglish() ? "Unassigned" : "未分类";
  unassigned.meta.deletable = false;
  unassigned.meta.renamable = false;
  unassigned.meta.draggable = false;
  unassigned.color = el::Color(0xFF000000u | kPluginUnassignedRgb);
  unassigned.is_unassigned = true;

  std::optional<size_t> ungrouped_sessions_ws_idx;
  for (size_t i = 0; i < groups.size(); ++i) {
    const auto& ws = groups[i];
    if (ws.key == "__ungrouped__") {
      ungrouped_sessions_ws_idx = i;
      continue;
    }
    const std::string gid = plugin::UiContributionStore::resolveWorkspaceGroup(snap, ws.workspace_id, ws.key);
    auto bit = bucket_idx_by_id.find(gid);
    if (bit != bucket_idx_by_id.end()) buckets[bit->second].ws_indices.push_back(i);
    else unassigned.ws_indices.push_back(i);
  }

  for (auto& b : buckets) computeBucketStatus(ctrl, groups, sessions, b);
  computeBucketStatus(ctrl, groups, sessions, unassigned);

  // 仅显示已归档模式：隐藏无匹配归档会话的空桶，若全局归档为空则展示标准空态
  if (archived_only) {
    buckets.erase(std::remove_if(buckets.begin(), buckets.end(),
                                 [](const CategoryBucket& b) { return b.session_count == 0; }),
                  buckets.end());
  }

  const bool show_unassigned =
      (!archived_only && (!unassigned.ws_indices.empty() ||
                          (drag->active && drag->kind == SidebarDragState::Kind::Workspace && snap.supports_assign))) ||
      (archived_only && unassigned.session_count > 0);
  if (show_unassigned) {
    buckets.push_back(std::move(unassigned));
  }

  // 检查全局空态（例如仅看已归档且没有任何归档会话）
  size_t total_vis_sessions = ungrouped_sessions_ws_idx ? groups[*ungrouped_sessions_ws_idx].session_indices.size() : 0;
  for (const auto& b : buckets) total_vis_sessions += b.session_count;
  if (archived_only && total_vis_sessions == 0) {
    flip->resetMotion();
    el::ui::Column(
        el::Mod().fillMaxWidth().padding(12.f, 80.f, 12.f, 24.f).gapSize(8.f).alignItems(el::Align::Center),
        [&]() {
          renderDshIcon(DshIcon::ArchiveBox, 24.f, pal.text_muted);
          el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
          ef.size = 13.f;
          el::ui::TextProps ep{ctrl->tr(L"暂无已归档会话", L"No archived sessions yet"),
                               el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          ep.fontSpec = &ef;
          el::ui::Text(ep);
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
                bp.fontSpec = &ef;
                el::ui::Text(bp);
              });
        });
    return;
  }

  float global_slot_y = 0.f;

  // 2) 进入式视图（Drill）：跟踪活跃会话变更自动定位，绝不覆盖用户手动点击返回
  if (is_drill) {
    const std::string& cur_sid = ctrl->activeSessionId();
    if (!cur_sid.empty() && cur_sid != last_followed_sid.peek()) {
      last_followed_sid.mutate() = cur_sid;
      for (const auto& b : buckets) {
        bool hit = false;
        for (size_t wi : b.ws_indices) {
          for (size_t si : groups[wi].session_indices) {
            if (sessions[si].id == cur_sid) {
              hit = true;
              break;
            }
          }
          if (hit) break;
        }
        if (hit) {
          ctrl->setSidebarGroupDrillId(full_mode_id, b.meta.id);
          break;
        }
      }
    }

    const std::string drill_id = ctrl->sidebarGroupDrillId(full_mode_id);
    const CategoryBucket* active_bucket = nullptr;
    if (!drill_id.empty()) {
      for (const auto& b : buckets) {
        if (b.meta.id == drill_id) {
          active_bucket = &b;
          break;
        }
      }
    }

    if (active_bucket) {
      // 钻入态：顶部返回条 + 该分类下全部工作区
      global_slot_y += 36.f;
      el::ui::Key(std::hash<std::string>{}("drill_bar:" + active_bucket->meta.id), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(34.f)
                .padding(4.f, 0.f, 6.f, 0.f)
                .gapSize(6.f)
                .alignItems(el::Align::Center),
            [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod()
                      .fixedWidth(26.f)
                      .fixedHeight(26.f)
                      .alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center)
                      .cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                  [ctrl, full_mode_id](el::Event& ev) {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      ctrl->setSidebarGroupDrillId(full_mode_id, {});
                      return true;
                    }
                    return false;
                  },
                  [&]() { renderDshIcon(DshIcon::ChevronLeft, 14.f, pal.text_secondary); });

              if (active_bucket->is_unassigned) {
                el::ui::Box(el::Mod().fixedWidth(8.f).fixedHeight(8.f).background(active_bucket->color).radius(4.f));
              } else {
                renderPluginSemanticIcon(active_bucket->meta.icon.empty() ? "grid" : active_bucket->meta.icon,
                                         14.f, active_bucket->color);
              }
              const std::wstring blbl_w = utf::utf8ToWide(active_bucket->meta.label);
              el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
              bf.size = 13.5f;
              bf.weight = 600;
              el::ui::TextProps bp{blbl_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              bp.fontSpec = &bf;
              bp.maxLines = 1;
              bp.ellipsis = true;
              el::ui::Text(bp, el::Mod().growWeight(1.f));
              renderCountBadge(pal, active_bucket->ws_indices.size());
            });
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
      });

      renderBucketWorkspaces(ctrl, pal, *active_bucket, 0, nested_enabled, drag, hc_group, flip,
                             watermarks, wm_motion_key, scroll_node, handoff, global_slot_y);
      flip->endFrame();
      return;
    }

    // 顶层分类卡列表
    for (const auto& b : buckets) {
      el::ui::Key(std::hash<std::string>{}("dcard:" + b.meta.id), [&]() {
        renderCategoryHeaderRow(ctrl, pal, snap, b, true, false, drag, hc_group,
                                [ctrl, full_mode_id, gid = b.meta.id]() {
                                  ctrl->setSidebarGroupDrillId(full_mode_id, gid);
                                });
      });
    }
    if (snap.supports_create) {
      el::ui::Key(0x4341544Eu, [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(32.f)
                .padding(9.f, 0.f)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            el::Color(0u), pal.bg_hover, 10.f, el::Color(0u), 0.f,
            [ctrl, snap](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->uiPluginHost().dispatchSlotAction(snap.plugin_id, "sidebar.workspace_groups", "create_group",
                                                        {{"modeId", snap.mode_id}});
                return true;
              }
              return false;
            },
            [&]() {
              renderDshIcon(DshIcon::PlusThin, 13.5f, pal.text_tertiary);
              el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
              af.size = 13.f;
              el::ui::TextProps ap{ctrl->tr(L"新建分类…", L"New category…"), el::Tk::kFontBase,
                                   el::Tk::kColorTextPlaceholder};
              ap.fontSpec = &af;
              el::ui::Text(ap);
            });
      });
    }
    flip->endFrame();
    return;
  }

  // 3) 树形展开模式（Tree）：依次渲染每个分类头 + 展开态桶内工作区树
  for (size_t bi = 0; bi < buckets.size(); ++bi) {
    const auto& b = buckets[bi];
    const bool expanded = !ctrl->isSidebarGroupCollapsed(full_mode_id, b.meta.id);
    global_slot_y += 34.f;
    el::ui::Key(std::hash<std::string>{}("cat:" + b.meta.id), [&]() {
      el::Modifier cmod = el::Mod().fillMaxWidth().gapSize(2.f);
      if (bi > 0) cmod.padding(0.f, 4.f, 0.f, 0.f);
      el::ui::Column(std::move(cmod), [&]() {
        renderCategoryHeaderRow(ctrl, pal, snap, b, false, expanded, drag, hc_group,
                                [ctrl, full_mode_id, gid = b.meta.id]() {
                                  ctrl->toggleSidebarGroupCollapsed(full_mode_id, gid);
                                });
        if (expanded) {
          renderBucketWorkspaces(ctrl, pal, b, 1, nested_enabled, drag, hc_group, flip,
                                 watermarks, wm_motion_key, scroll_node, handoff, global_slot_y);
        }
      });
    });
  }

  // 保留无真实工作区归属的散落会话（对齐原版尾部「未分组」规则）
  if (ungrouped_sessions_ws_idx.has_value()) {
    const auto& ug = groups[*ungrouped_sessions_ws_idx];
    if (!ug.session_indices.empty()) {
      const float ws_slot_y = global_slot_y;
      global_slot_y += 34.f;
      el::ui::Key(0x554E4752u, [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 6.f, 0.f, 0.f).gapSize(2.f), [&]() {
          renderWorkspaceGroupRow(ctrl, pal, ug, ug.expanded, false, drag, hc_group, flip, ws_slot_y, {});
          if (ug.expanded) {
            const std::string& active_id = ctrl->activeSessionId();
            for (size_t si : ug.session_indices) {
              const auto& row = sessions[si];
              const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == active_id);
              const float s_slot = global_slot_y;
              global_slot_y += 34.f;
              el::ui::Key(std::hash<std::string>{}(row.id), [&]() {
                renderSessionListRow(ctrl, pal, row, ug.key, selected, true, 0, drag, hc_group,
                                     flip, s_slot, scroll_node, handoff);
              });
            }
          }
        });
      });
    }
  }

  if (snap.groups.empty() && snap.supports_create && !archived_only) {
    el::ui::Key(0x43415445u, [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(32.f)
              .padding(9.f, 4.f)
              .gapSize(6.f)
              .alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 10.f, el::Color(0u), 0.f,
          [ctrl, snap](el::Event& ev) {
            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
              ctrl->uiPluginHost().dispatchSlotAction(snap.plugin_id, "sidebar.workspace_groups", "create_group",
                                                      {{"modeId", snap.mode_id}});
              return true;
            }
            return false;
          },
          [&]() {
            renderDshIcon(DshIcon::PlusThin, 13.5f, pal.accent);
            el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
            af.size = 13.f;
            el::ui::TextProps ap{ctrl->tr(L"新建第一个分类…", L"Create your first category…"),
                                 el::Tk::kFontBase, el::Tk::kColorPrimary};
            ap.fontSpec = &af;
            el::ui::Text(ap);
          });
    });
  }

  flip->endFrame();
}

}  // namespace dsh::ui
