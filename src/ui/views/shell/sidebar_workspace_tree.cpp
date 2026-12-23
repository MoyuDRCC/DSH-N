#include "ui/views/shell/shell_views.h"

#include "base/time_utils.h"
#include "ui/state/session_log_ops.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/shell/sidebar_internal.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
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
constexpr float kContentTopPadPx = 6.f;

bool hasNonWhitespace(std::wstring_view s) noexcept {
  for (wchar_t ch : s) {
    if (!std::iswspace(ch)) return true;
  }
  return false;
}

// 子代理/侧会话不单独出现在普通侧栏列表，高亮沿 origin 父链回退到最近普通祖先（缺父或环即停止）。
std::string sidebarSelectedRowId(const std::vector<SessionListRow>& sessions, std::string_view active_id) {
  std::string cur(active_id);
  std::unordered_set<std::string> seen;
  while (!cur.empty() && seen.insert(cur).second) {
    auto it = std::find_if(sessions.begin(), sessions.end(), [&](const SessionListRow& r) { return r.id == cur; });
    if (it == sessions.end()) break;
    if (it->origin != "subagent" && it->origin != "side") break;
    cur = it->parent_session_id;
  }
  return cur;
}

// 拖拽排序跟手半透明幽灵预览卡片（局部 Scope 隔离跟手位置，零全树重组）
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
                                     const DshPalette& pal,
                                     el::State<el::Point> preview_pos) {
  if (!drag || !drag->active || drag->preview_title.empty()) return;

  el::ui::Scope([&]() {
    const el::Point pos = preview_pos.get();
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
    os.at = {pos.x + 12.f, std::max(8.f, pos.y - 16.f)};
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
  });
}

// 列表内容层单一 drawOver 视觉载荷：零布局跳动、无裁剪残影绘制拖拽插入线
struct ContentDropLineVisual : el::VisualBase {
  std::shared_ptr<SidebarDragState> drag;
  el::Color accent;
};

void drawContentDropInsertionOver(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ContentDropLineVisual*>(vp);
  if (!v.drag || !v.drag->active || v.drag->drop_target_id.empty()) return;

  const auto& drag = *v.drag;
  el::Rect target_rect{};
  bool found = false;
  for (const auto& entry : drag.rows) {
    if (entry.kind != drag.kind || entry.id != drag.drop_target_id) continue;
    if (drag.kind == SidebarDragState::Kind::Session && entry.scope_key != drag.scope_key) continue;
    const el::NodeRef ref = (entry.kind == SidebarDragState::Kind::Workspace && entry.group_node.valid())
                                ? entry.group_node
                                : entry.node;
    if (ref.valid() && el::nodeRect(ref, &target_rect) && target_rect.h > 0.f) {
      found = true;
      break;
    }
  }
  if (!found) return;

  const float cy = drag.drop_after ? (target_rect.bottom() + 1.f) : (target_rect.y - 1.f);
  const float line_x = v.bounds.x + kSidebarRowInsetX;
  const float line_w = std::max(0.f, v.bounds.w - kSidebarRowInsetX * 2.f - 2.f);
  paintDropInsertionLine(cv, line_x, line_w, cy, v.accent);
}

// 轻量不可命中退场覆盖层：直接复用 elcpp 原生组件渲染 100ms 退场淡出行，避免手绘假字失真
void renderExitingRowsOverlay(const std::shared_ptr<SidebarFlipTracker>& flip,
                              const DshPalette& pal,
                              double now_ms) {
  if (!flip || flip->exiting_rows.empty() || el::isReducedMotion()) return;

  el::EmitSpec layer_spec;
  layer_spec.kind = el::ComponentKind::Box;
  layer_spec.layout = el::LayoutKind::Stack;
  layer_spec.hitTestable = false;
  layer_spec.inert = true;

  el::Emit(layer_spec, el::Mod().fillMaxWidth().padding(0.f, 0.f, 2.f, 0.f), [&]() {
    for (const auto& ex : flip->exiting_rows) {
      const double elapsed = now_ms - ex.start_ms;
      if (elapsed >= SidebarFlipTracker::kFadeDurationMs) continue;
      const float raw = static_cast<float>(std::clamp(elapsed / SidebarFlipTracker::kFadeDurationMs, 0.0, 1.0));
      const float op = 1.f - el::ease(el::Easing::EaseOut, raw);
      if (op <= 0.01f) continue;

      el::ui::Key(sidebarKeyHash("exit:", ex.key), [&]() {
        el::ui::Box(
            el::Mod()
                .fillMaxWidth()
                .padding(kSidebarRowInsetX, 0.f)
                .translate(0.f, kContentTopPadPx + ex.ghost.slot_y)
                .opacity(op),
            [&]() {
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .fixedHeight(32.f)
                      .padding(ex.ghost.pad_left, 0.f, 8.f, 0.f)
                      .gapSize(6.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    el::ui::Box(
                        el::Mod()
                            .fixedWidth(16.f)
                            .fixedHeight(16.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center),
                        [&]() {
                          if (ex.ghost.is_workspace) {
                            if (ex.ghost.is_ssh) {
                              renderDshIcon(DshIcon::TerminalPrompt, 14.5f, pal.text_tertiary);
                            } else if (ex.ghost.expanded) {
                              renderDshIcon(DshIcon::FolderOpen, 15.f, pal.text_tertiary);
                            } else {
                              renderVecIcon(L"folder", 14.5f, pal.text_tertiary);
                            }
                          }
                        });
                    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                    tf.size = 14.f;
                    tf.weight = 400;
                    el::ui::TextProps tp{ex.ghost.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    tp.fontSpec = &tf;
                    tp.maxLines = 1;
                    tp.ellipsis = true;
                    el::ui::Text(tp, el::Mod().growWeight(1.f));
                  });
            });
      });
    }
  });
}

// 构建单帧侧栏共享只读上下文（插件快照按代次零锁表零深拷贝复用）
SidebarFrameCtx buildSidebarFrameCtx(const std::shared_ptr<AppController>& ctrl,
                                     const std::string& active_plugin_mode,
                                     SidebarPluginCache& pcache) {
  SidebarFrameCtx ctx;
  ctx.now_epoch_ms = nowEpochMs();
  ctx.live_running_ids = ctrl->collectLiveRunningSessionIds();
  ctx.subagent_catalog = &ctrl->subagentCatalogStore();
  ctx.active_plugin_mode_id = active_plugin_mode;
  if (auto cstore = ctrl->uiPluginHost().uiContributions()) {
    const uint64_t g = cstore->generation();
    if (pcache.gen != g) {
      pcache.gen = g;
      pcache.group_modes = cstore->listSidebarGroupModes();
      pcache.session_plugin_menus = cstore->listMenus("session.context");
      pcache.workspace_plugin_menus = cstore->listMenus("workspace.context");
      pcache.view_option_plugin_menus = cstore->listMenus("sidebar.view_options");
      pcache.header_add_plugin_menus = cstore->listMenus("sidebar.header_add");
      pcache.workspace_header_actions = cstore->listWorkspaceHeaderActions();
      pcache.has_any_groups = false;
      for (const auto& m : pcache.group_modes) {
        if (!m.groups.empty()) {
          pcache.has_any_groups = true;
          break;
        }
      }
      pcache.has_session_badges = cstore->hasAnySessionBadges();
      pcache.has_workspace_marks = cstore->hasAnyWorkspaceMarks();
    }
    ctx.plugins = &pcache;
  }
  const auto& cfg = ctrl->config();
  ctx.sc_rename = formatShortcutDisplay(cfg, "session.rename");
  ctx.sc_toggle_read = formatShortcutDisplay(cfg, "session.toggleRead");
  ctx.sc_fork = formatShortcutDisplay(cfg, "session.fork");
  ctx.sc_archive = formatShortcutDisplay(cfg, "session.archive");
  ctx.sc_new_session = formatShortcutDisplay(cfg, "session.new");
  return ctx;
}

}  // namespace

void renderSidebarEmptyState(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             bool archived_only) {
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
}

// 渲染「展开其余 N 个会话 / 收起」无底色文本按钮（局部 Scope 隔离悬停态，对齐原版 .sessionOverflowButton）
void renderSessionOverflowButton(std::wstring_view label,
                                 float pad_left,
                                 std::function<void()> onClick) {
  auto hovered = el::ui::UseState(false);
  el::ui::Scope([&]() {
    el::ui::Box(el::Mod().fillMaxWidth().padding(kSidebarRowInsetX, 0.f), [&]() {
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
    });
  });
}

// 共享工作区会话列表 + +5 递增水位线渲染（空白占位行不计入基础 5 条配额，供标准树与插件分类树共用）
void renderWorkspaceSessionItemsWithWatermark(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const WorkspaceGroup& group,
    const std::string& active_id,
    const std::string& reveal_id,
    const std::shared_ptr<SidebarDragState>& drag,
    const std::shared_ptr<HoverCardGroupState>& hc_group,
    const std::shared_ptr<SidebarFlipTracker>& flip,
    const std::shared_ptr<std::unordered_map<std::string, size_t>>& watermarks,
    el::State<uint64_t> wm_motion_key,
    el::State<el::NodeRef> scroll_node,
    const std::shared_ptr<SidebarScrollHandoff>& handoff,
    const SidebarFrameCtx& frame_ctx,
    float& global_slot_y,
    std::string_view ovf_key_prefix,
    int depth_override) {
  const int eff_depth = (depth_override >= 0) ? depth_override : group.depth;
  const auto& sessions = ctrl->sessions();
  const std::string selected_id = sidebarSelectedRowId(sessions, active_id);
  // 空白占位行位于组首且不占用基础 5 条配额（对齐原版 WorkspaceBrowser.tsx）
  size_t leading_blank = 0;
  for (size_t idx : group.session_indices) {
    if (sessions[idx].blank) ++leading_blank;
    else break;
  }
  const size_t base_quota = kSessionWatermarkBase + leading_blank;
  size_t baseline = base_quota;
  for (size_t pos = base_quota; pos < group.session_indices.size(); ++pos) {
    const auto& r = sessions[group.session_indices[pos]];
    const bool is_reveal = (!reveal_id.empty() && r.id == reveal_id);
    const bool attention =
        (pos < kSessionWatermarkAutoMax + leading_blank) &&
        ((r.id == selected_id) || frame_ctx.isSessionLive(r) ||
         !r.pending_interaction.empty() || (!r.archived && (r.unread || r.failed)));
    if (attention || is_reveal) baseline = std::max(baseline, pos + 1);
  }
  size_t stored_wm = base_quota;
  if (auto wit = watermarks->find(group.key); wit != watermarks->end()) {
    stored_wm = wit->second;
  }
  if (baseline > stored_wm) {
    (*watermarks)[group.key] = baseline;
    stored_wm = baseline;
  }
  const size_t visible_limit = std::min(std::max(baseline, stored_wm), group.session_indices.size());
  const size_t hidden_count = group.session_indices.size() - visible_limit;
  const bool has_overflow = (group.session_indices.size() > baseline);

  for (size_t pos = 0; pos < visible_limit; ++pos) {
    const auto& row = sessions[group.session_indices[pos]];
    const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == selected_id);
    const float sess_slot_y = global_slot_y;
    global_slot_y += 34.f;
    el::ui::Key(sidebarKeyHash("srw:", row.id), [&]() {
      renderSessionListRow(ctrl, pal, row, group.key, selected, true, eff_depth,
                           drag, hc_group, flip, sess_slot_y, scroll_node, handoff, frame_ctx);
    });
  }

  if (has_overflow) {
    global_slot_y += 30.f;
    const float btn_pad_l = kSidebarOverflowPadL + static_cast<float>(eff_depth) * kSidebarDepthStep;
    const std::wstring lbl =
        (hidden_count > 0)
            ? (ctrl->isEnglish()
                   ? (L"Show " + std::to_wstring(hidden_count) + L" more sessions")
                   : (L"展开其余 " + std::to_wstring(hidden_count) + L" 个会话"))
            : std::wstring(ctrl->tr(L"收起", L"Show less"));
    el::ui::Key(sidebarKeyHash(ovf_key_prefix, group.key), [&]() {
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
            wm_motion_key.set(wm_motion_key.peek() + 1u);
          });
    });
  }
}

void renderSidebarWorkspaceTree(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                float scrollbar_opacity,
                                const std::shared_ptr<SidebarScrollHandoff>& handoff,
                                const std::shared_ptr<HoverCardGroupState>& hc_group) {
  auto drag_state = el::ui::UseMemo<std::shared_ptr<SidebarDragState>>(
      1u, []() { return std::make_shared<SidebarDragState>(); });
  auto watermarks = el::ui::UseMemo<std::shared_ptr<std::unordered_map<std::string, size_t>>>(
      2u, []() { return std::make_shared<std::unordered_map<std::string, size_t>>(); });
  auto flip = el::ui::UseMemo<std::shared_ptr<SidebarFlipTracker>>(
      4u, []() { return std::make_shared<SidebarFlipTracker>(); });
  auto plugin_cache = el::ui::UseMemo<std::shared_ptr<SidebarPluginCache>>(
      6u, []() { return std::make_shared<SidebarPluginCache>(); });
  auto scroll_node = el::ui::UseState<el::NodeRef>(el::NodeRef{});
  auto content_node = el::ui::UseState<el::NodeRef>(el::NodeRef{});
  auto drag_preview_pos = el::ui::UseState<el::Point>(el::Point{0.f, 0.f});
  auto tree_anim_tick = el::ui::UseState<uint64_t>(0u);
  auto tree_tick_armed = el::ui::UseState<bool>(false);
  auto last_scroll_y = el::ui::UseState<float>(0.f);
  auto wm_motion_key = el::ui::UseState<uint64_t>(0u);
  auto last_filter_mode = el::ui::UseState<int>(static_cast<int>(ctrl->sessionFilterMode()));
  if (last_filter_mode.peek() != static_cast<int>(ctrl->sessionFilterMode())) {
    last_filter_mode.mutate() = static_cast<int>(ctrl->sessionFilterMode());
    watermarks->clear();
  }
  auto scheduleLocalTreeTick = [tree_anim_tick, tree_tick_armed]() mutable {
    if (!tree_tick_armed.valid() || tree_tick_armed.peek()) return;
    tree_tick_armed.mutate() = true;
    el::postDelayed(1.0 / 60.0, [tree_anim_tick, tree_tick_armed]() mutable {
      if (!tree_tick_armed.valid() || !tree_anim_tick.valid()) return;
      tree_tick_armed.mutate() = false;
      tree_anim_tick.set(tree_anim_tick.peek() + 1u);
    });
  };
  flip->on_tick = scheduleLocalTreeTick;
  drag_state->on_target_change = scheduleLocalTreeTick;
  drag_state->on_preview_move = [drag_preview_pos](float x, float y) mutable {
    if (drag_preview_pos.valid()) drag_preview_pos.set(el::Point{x, y});
  };

  const std::string active_plugin_mode = ctrl->activePluginGroupModeId();
  const SidebarFrameCtx frame_ctx = buildSidebarFrameCtx(ctrl, active_plugin_mode, *plugin_cache);
  renderWorkspaceSectionHeader(ctrl, pal, hc_group, frame_ctx);

  // React 座位：侧栏工作区目录流槽位（无条目时不占位）
  ctrl->uiPluginHost().renderSeat(pal, "sidebar.workspaces.directoryFlow", 28.f);

  // 工作区列表主体与行动画步进收敛在独立局部 Scope，不波及标题栏、聊天区与右侧 Dock
  el::ui::Scope([&]() {
    (void)tree_anim_tick.get();
    (void)wm_motion_key.get();

    // 拖拽自动滚屏期间指针即使静止也依据上一帧最新布局坐标刷新插入线目标
    if (drag_state->active) {
      drag_state->updateDropTarget(drag_state->pointer_y);
    }
    drag_state->beginFrame();

    // 更新滚动交接所需的视口滚动位置与溢出状态；滚动时立即收起当前悬浮卡片避免错位追随
    el::Rect scroll_viewport{};
    bool has_viewport = false;
    float cur_scroll_y = 0.f;
    float max_scroll_y = 0.f;
    if (scroll_node.peek().valid() && content_node.peek().valid()) {
      el::Rect sr{}, cr{};
      if (el::nodeRect(scroll_node.peek(), &sr) && el::nodeRect(content_node.peek(), &cr)) {
        scroll_viewport = sr;
        has_viewport = true;
        cur_scroll_y = el::nodeScrollOffset(scroll_node.peek());
        max_scroll_y = std::max(0.f, cr.h - sr.h);
        if (std::fabs(cur_scroll_y - last_scroll_y.peek()) > 0.5f) {
          last_scroll_y.mutate() = cur_scroll_y;
          hc_group->closeActive();
        }
        if (handoff) {
          const float combined_overflow = std::max(0.f, cr.h + handoff->laid_out_nav_offset - sr.h);
          const float effective_overflow = ctrl->isSidebarSearchOpen()
              ? std::max(combined_overflow, handoff->nav_height)
              : combined_overflow;
          handoff->list_scroll_ref = scroll_node.peek();
          handoff->list_scroll_y = cur_scroll_y;
          handoff->combined_overflow = combined_overflow;
          handoff->max_nav_offset = std::min(handoff->nav_height, effective_overflow);
          handoff->list_max_scroll_y = max_scroll_y;
          handoff->list_overflow = (effective_overflow > 1.f);
          handoff->list_measured = true;
          if (handoff->nav_offset > handoff->max_nav_offset + 0.5f) {
            handoff->notifyChanged();
          }
        }
      }
    }

    // 拖拽排序靠近视口上下 48px 边缘带时自动平滑滚动（到顶/到底边界停止空转，通过局部 tick 步进）
    const double now_ms = el::animationNowMs();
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
      if (std::fabs(vel_px_per_ms) > 0.01f) {
        const double dt_ms = drag_state->last_auto_scroll_ms > 0.0
                                 ? std::min(50.0, std::max(1.0, now_ms - drag_state->last_auto_scroll_ms))
                                 : 16.0;
        const float step_px = vel_px_per_ms * static_cast<float>(dt_ms);
        bool moved = false;
        if (handoff && handoff->scrollSplit(step_px)) {
          moved = true;
        } else if (scroll_node.peek().valid()) {
          const float cur = el::nodeScrollOffset(scroll_node.peek());
          const float next = std::clamp(cur + step_px, 0.f, max_scroll_y);
          if (std::fabs(next - cur) > 0.25f) {
            el::setScrollOffset(scroll_node.peek(), next);
            moved = true;
          }
        }
        if (moved) {
          drag_state->last_auto_scroll_ms = now_ms;
          scheduleLocalTreeTick();
        } else {
          drag_state->last_auto_scroll_ms = 0.0;
        }
      } else {
        drag_state->last_auto_scroll_ms = 0.0;
      }
    }

    drag_state->cross_group_mode = false;
    drag_state->active_plugin_mode_id.clear();

    const std::wstring& filter = ctrl->sidebarFilter();
    const bool search_active = hasNonWhitespace(filter);

    SidebarFlipTracker::ResetKey flip_reset_key{
        static_cast<int>(ctrl->sessionGroupMode()),
        static_cast<int>(ctrl->sessionOrderMode()),
        static_cast<int>(ctrl->sessionFilterMode()),
        wm_motion_key.peek(),
        ctrl->sidebarGroupNested(),
        active_plugin_mode,
        (ctrl->sidebarGroupView() == "drill") ? 1 : 0,
        active_plugin_mode.empty() ? std::string{} : ctrl->sidebarGroupDrillId(active_plugin_mode),
        search_active,
    };
    flip->beginFrame(flip_reset_key, drag_state->active);

    const auto& sessions = ctrl->sessions();
    const auto& groups = ctrl->workspaceGroups();
    const std::string& active_id = ctrl->activeSessionId();
    const std::string selected_id = sidebarSelectedRowId(sessions, active_id);
    const std::string& reveal_id = ctrl->pendingRevealSessionId();
    const std::string active_ws_key = ctrl->activeWorkspaceUtf8().empty()
                                          ? std::string{}
                                          : normalizeWorkspacePathKey(ctrl->activeWorkspaceUtf8());
    const bool is_flat = active_plugin_mode.empty() && (ctrl->sessionGroupMode() == SessionGroupMode::Flat);
    const float view_top = has_viewport ? cur_scroll_y : -1.f;
    const float view_bottom = has_viewport ? (cur_scroll_y + scroll_viewport.h) : -1.f;

    el::ui::ScrollProps sp;
    sp.showBar = true;  // 始终由 barOpacity 驱动静默淡出，配合 Stable 槽位避免显隐引发行宽抖动
    sp.barOpacity = scrollbar_opacity;
    sp.gutter = el::ScrollbarGutter::Stable;

    // 捕获阶段监听列表区 PointerDown：同步清除鼠标触发的焦点模态（兼容左/右/中键与子按钮），并激活 AnimatedRows
    el::EmitSpec list_wrap_spec;
    list_wrap_spec.kind = el::ComponentKind::Box;
    list_wrap_spec.layout = el::LayoutKind::Stack;
    list_wrap_spec.hitTestable = true;
    list_wrap_spec.capture = true;
    list_wrap_spec.onEvent = [hc_group, flip](el::Event& ev) {
      if (ev.type == el::EventType::PointerEnter) hc_group->enterList();
      else if (ev.type == el::EventType::PointerLeave) hc_group->leaveList();
      else if (ev.type == el::EventType::PointerDown) {
        hc_group->clearKeyboardFocus();
        flip->arm();
      }
      return false;
    };
    el::Emit(
        list_wrap_spec,
        el::Mod().fillMaxWidth().growWeight(1.f).clipContent(),
      [&]() {
        scroll_node.mutate() = el::ui::Scroll(sp, el::Mod().fillMaxSize(), [&]() {
          el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
            auto drop_vis = std::make_shared<ContentDropLineVisual>();
            drop_vis->drag = drag_state;
            drop_vis->accent = pal.accent;

            el::EmitSpec content_spec;
            content_spec.kind = el::ComponentKind::Box;
            content_spec.layout = el::LayoutKind::Column;
            content_spec.visual = drop_vis;
            content_spec.drawOver = drawContentDropInsertionOver;

            // 顶部预留 6px 缓冲区保证首行上方插入线尖角完全落在 content_node 内不被裁剪
            content_node.mutate() = el::Emit(
                content_spec,
                el::Mod().fillMaxWidth().padding(0.f, kContentTopPadPx, 2.f, 20.f).gapSize(2.f),
                [&]() {
                  if (ctrl->isLoadingSessions()) {
                    flip->resetMotion();
                    el::ui::Key(0x534B30u, [&]() { renderSearchSkeletonRow(pal.bg_skeleton); });
                    el::ui::Key(0x534B31u, [&]() { renderSearchSkeletonRow(pal.bg_skeleton); });
                    return;
                  }

                  // A) 搜索模式（独立 Key 隔离 Hook 槽位，避免退出搜索覆盖插件 Drill 状态）
                  if (search_active) {
                    flip->resetMotion();
                    el::ui::Key(0x5352434856ULL, [&]() {
                      renderSidebarSearchResults(ctrl, pal, filter, active_id, frame_ctx);
                    });
                    return;
                  }

                  // B-0) 外部插件接管工作区分组模式（独立 Key 隔离 Hook 槽位）
                  if (!active_plugin_mode.empty()) {
                    el::ui::Key(0x504C475250ULL, [&]() {
                      renderSidebarPluginGroupedTree(ctrl, pal, active_plugin_mode, drag_state, hc_group, flip,
                                                     watermarks, wm_motion_key, scroll_node, handoff, frame_ctx);
                    });
                    return;
                  }

                  // B) 常规列表：检查「仅显示已归档」与无会话空态（对齐原版 EmptySessions margin-top: 80px）
                  size_t total_visible_sessions = 0;
                  for (const auto& g : groups) total_visible_sessions += g.session_indices.size();

                  const bool archived_only = (ctrl->sessionFilterMode() == SessionFilterMode::Archived);
                  if ((archived_only && total_visible_sessions == 0) ||
                      (!archived_only && (groups.empty() || (is_flat && total_visible_sessions == 0)))) {
                    flip->resetMotion();
                    renderSidebarEmptyState(ctrl, pal, archived_only);
                    return;
                  }

                  // C) 渲染单列表（Flat，无虚拟工作区头）或 工作区 / 工作区树分组
                  if (is_flat) {
                    if (!groups.empty()) {
                      const auto& flat_grp = groups.front();
                      float flat_slot_y = 0.f;
                      for (size_t idx : flat_grp.session_indices) {
                        const auto& row = sessions[idx];
                        const bool selected = (ctrl->activePage() == MainPage::Chat && row.id == selected_id);
                        const float row_slot_y = flat_slot_y;
                        flat_slot_y += 34.f;
                        el::ui::Key(sidebarKeyHash("flt:", row.id), [&]() {
                          renderSessionListRow(ctrl, pal, row, flat_grp.key, selected, false, 0, drag_state,
                                               hc_group, flip, row_slot_y, scroll_node, handoff, frame_ctx);
                        });
                      }
                    }
                    flip->endFrame(now_ms, view_top, view_bottom);
                    return;
                  }

                  // 构建工作区树父子索引：对齐原版 renderGroup（工作区行 → 展开的子工作区 → 本工作区会话 → 展开其余按钮）
                  auto group_parent_map = std::make_shared<std::unordered_map<std::string, std::string>>();
                  std::unordered_map<std::string, std::vector<size_t>> children_by_parent;
                  std::vector<size_t> root_indices;
                  group_parent_map->reserve(groups.size());
                  for (size_t i = 0; i < groups.size(); ++i) {
                    (*group_parent_map)[groups[i].key] = groups[i].parent_key;
                  }
                  for (size_t i = 0; i < groups.size(); ++i) {
                    std::string pk = groups[i].parent_key;
                    if (!pk.empty() && !group_parent_map->contains(pk)) pk.clear();
                    if (pk.empty()) root_indices.push_back(i);
                    else children_by_parent[pk].push_back(i);
                  }

                  std::unordered_set<std::string> active_ws_ancestors;
                  if (!active_ws_key.empty() && ctrl->activePage() == MainPage::Chat) {
                    auto pit = group_parent_map->find(active_ws_key);
                    while (pit != group_parent_map->end() && !pit->second.empty()) {
                      active_ws_ancestors.insert(pit->second);
                      pit = group_parent_map->find(pit->second);
                    }
                  }

                  // 统一全局顺序槽位：折叠/展开直接走 AnimatedRows 风格 200ms 滑移 + 100ms 进退场淡入淡出
                  float global_slot_y = 0.f;
                  auto renderTreeGroup = [&](auto&& self_fn, size_t g_idx, bool add_top_gap) -> void {
                    const auto& group = groups[g_idx];
                    if (add_top_gap) global_slot_y += 2.f;

                    const bool contains_active =
                        (ctrl->activePage() == MainPage::Chat && !active_ws_key.empty() && group.key == active_ws_key);
                    const bool is_active_ws =
                        (group.expanded && contains_active) || active_ws_ancestors.contains(group.key);

                    auto drop_group_watermarks = makeDropGroupWatermarksCallback(
                        watermarks, wm_motion_key, group_parent_map, group.key);

                    const float ws_slot_y = global_slot_y;
                    global_slot_y += 34.f;
                    el::ui::Key(sidebarKeyHash("ws:", group.key), [&]() {
                      // 工作区组间保留 4px 间距（外层 Column 已有 2px gap，此处补 2px 上内边距）
                      el::Modifier grp_mod = el::Mod().fillMaxWidth().gapSize(2.f);
                      if (add_top_gap) grp_mod.padding(0.f, 2.f, 0.f, 0.f);
                      const el::NodeRef grp_ref = el::ui::Column(std::move(grp_mod), [&]() {
                        renderWorkspaceGroupRow(ctrl, pal, group, group.expanded, is_active_ws, drag_state,
                                                hc_group, flip, ws_slot_y, drop_group_watermarks, frame_ctx);

                        if (group.expanded) {
                          // 1) 子工作区（排在父工作区自身会话之前，与原版 WorkspaceBrowser.tsx 一致）
                          if (auto cit = children_by_parent.find(group.key); cit != children_by_parent.end()) {
                            for (size_t ci = 0; ci < cit->second.size(); ++ci) {
                              self_fn(self_fn, cit->second[ci], ci > 0);
                            }
                          }

                          // 2+3) 当前工作区的可见会话行 + 展开其余按钮
                          renderWorkspaceSessionItemsWithWatermark(
                              ctrl, pal, group, selected_id, reveal_id, drag_state, hc_group, flip,
                              watermarks, wm_motion_key, scroll_node, handoff, frame_ctx, global_slot_y, "ovf:");
                        }
                      });
                      // 登记工作区整组外层容器，使拖拽工作区时整组区域皆可命中并准确绘制底部插入线
                      drag_state->attachWorkspaceGroupNode(group.key, grp_ref);
                    });
                  };

                  for (size_t ri = 0; ri < root_indices.size(); ++ri) {
                    renderTreeGroup(renderTreeGroup, root_indices[ri], ri > 0);
                  }
                  flip->endFrame(now_ms, view_top, view_bottom);
                });

            // 退场淡出覆盖层：100ms 原生组件级淡出，零命中干扰
            renderExitingRowsOverlay(flip, pal, now_ms);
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
  });

  // 拖拽工作区/会话时渲染跟手半透明幽灵预览卡片（独立同级 Scope，不触发工作区列表树重组）
  renderSidebarDragPreviewOverlay(drag_state, pal, drag_preview_pos);
}

}  // namespace dsh::ui
