#pragma once

#include "el/widgets/interaction.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string_view>

namespace dsh::ui {

// 统一悬停态维护与松开触发点击（避免按下即生效，支持不可点击行保持静默）
inline el::EventFn makeHoverClickHandler(el::State<bool> hover_st, bool clickable, std::function<void()> on_click) {
  el::EventFn click_fn = clickable ? el::ui::makeClickHandler(std::move(on_click)) : el::EventFn{};
  return [hover_st, clickable, click_fn = std::move(click_fn)](el::Event& ev) mutable {
    if (!clickable) return false;
    if (ev.type == el::EventType::PointerEnter) { hover_st.set(true); return false; }
    if (ev.type == el::EventType::PointerLeave) { hover_st.set(false); return false; }
    return click_fn ? click_fn(ev) : false;
  };
}

bool containsInsensitiveW(std::wstring_view haystack, std::wstring_view needle);

// 无边框标题栏统一双击最大化与拖拽手势处理
bool handleTitleBarDragOrMaximize(el::State<double> last_drag_click, el::Event& ev);

// 同步当前帧侧栏/右侧栏动画宽度，供主内容区居中列在展开/收起过渡期间平滑跟随
void setLiveAnimatedPanelWidths(float left_w, float right_w) noexcept;

// 聊天流滚动容器上下文（经 el::ui::Provide 注入，供吸顶代码块定位与滚动自动收起点击态 Tooltip）
struct ChatStreamRefContext {
  el::NodeRef ref{};
  uint64_t scroll_dismiss_epoch = 0;
  std::shared_ptr<int> open_click_tooltips;
  // 提供显式值判等使 el::ui::Provide 启用版本追踪，避免下游 MemoScope 被永久击穿
  bool operator==(const ChatStreamRefContext& o) const noexcept {
    return ref.p == o.ref.p && scroll_dismiss_epoch == o.scroll_dismiss_epoch &&
           open_click_tooltips == o.open_click_tooltips;
  }
};

// 解析并异步缓存 Markdown 图片（委托 AppController 持有的有界 MarkdownImageCache）
el::ImageHandle resolveMarkdownImageCached(const std::shared_ptr<AppController>& ctrl,
                                           std::wstring_view url,
                                           std::wstring* local_path_out = nullptr);
uint64_t markdownImageCacheVersion(const std::shared_ptr<AppController>& ctrl) noexcept;

// 计算当前主内容区可用宽度（扣除侧栏与右侧工作台）
float resolveCenterPaneWidth(const std::shared_ptr<AppController>& ctrl);

// 平滑数值过渡状态（cubic-bezier(0.4, 0, 0.2, 1)，静默期零定时器与零 CPU）
struct SmoothTransition {
  float value = 0.f;
  float from = 0.f;
  float target = 0.f;
  double start_ms = 0.0;
  double duration_ms = 260.0;
  bool initialized = false;
  bool active = false;
  bool tick_scheduled = false;
};

// 推进一步平滑过渡并返回当前插值结果（snap=true 时立即落位无动画）
float stepSmoothTransition(const std::shared_ptr<SmoothTransition>& st,
                           float desired,
                           double duration_ms = 260.0,
                           bool snap = false);

// 带 120ms 0°↔180° 平滑旋转微动效的下拉箭头（内置 Key 隔离条件调用）
void renderAnimatedChevron(bool open,
                           float size,
                           el::Color color,
                           el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 共享内容宽度轴：clamp(680, col * 0.64, 880)
float resolveChatContentWidth(const std::shared_ptr<AppController>& ctrl);

// 响应式水平居中单栏容器
void renderCenteredColumn(const std::shared_ptr<AppController>& ctrl,
                          float max_w,
                          float horiz_pad,
                          float gap,
                          el::Slot content);

// 零重组平滑悬停容器（基于引擎 hoverT/activeT 60fps 自动插值，支持按压态底色、禁用拦截与键盘聚焦）
void renderHoverSurface(el::LayoutKind layout,
                        el::Modifier mod,
                        el::Color rest_bg,
                        el::Color hover_bg,
                        float radius,
                        el::Color border_col,
                        float border_w,
                        el::EventFn on_event,
                        el::Slot content,
                        el::Color active_bg = el::Color(0u),
                        bool focusable = false,
                        bool disabled = false);

// Windows 11 规格原生矢量窗口控制按钮（46×40，关闭按钮悬停红底白图标）
void renderWindowCaptionButtons(const DshPalette& pal);

// Windows 40px 顶部标题栏（承载侧栏切换、折叠态新会话、拖拽区与窗口控制按钮）
void renderWindowsTitleBar(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           el::State<double> last_drag_click);

// 左上角 16px 圆角嵌合画布框架
void renderRoundedCanvasFrame(const DshPalette& pal, bool round_top_left, el::Slot content);

// 极简发丝拖拽分隔条（hit_width 控制实际可命中宽度，offset_x 用于在覆盖层中居中跨骑边界）
void renderVerticalDragSplitter(const DshPalette& pal,
                                bool show_resting_line,
                                float current_width,
                                bool drag_grows_left,
                                std::function<void(float)> on_width_change,
                                bool show_hover_grip = true,
                                float hit_width = 10.f,
                                float offset_x = 0.f,
                                bool keyboard_resizable = false,
                                float min_width = 0.f,
                                float max_width = 0.f);

// 非交互穿透纵向线性渐变遮罩（用于列表/消息流边缘渐隐）
void renderVerticalFadeMask(el::Color top_color, el::Color bottom_color, float height);

// 非交互穿透底部渐隐覆盖层（通过有限约束 measure 占满父 Stack 绘制底缘渐变，零事件拦截）
void renderBottomFadeOverlay(el::Color bg_color, float height);

// 有界自适应高度滚动容器：内容不足 max_h 时自动贴合自然高度（杜绝空白撑满），超出时可滚动并由 drawOver 绘制动态上下渐隐
el::NodeRef renderBoundedScrollContainer(float max_h,
                                         bool edge_fade,
                                         el::Color fade_bg,
                                         float fade_h,
                                         float content_right_pad,
                                         float content_gap,
                                         el::Slot content,
                                         el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 轻量无框图标按钮（内置 60fps 平滑悬停淡底反馈）
void renderSmallIconBtn(float box_sz,
                        el::Slot icon_slot,
                        std::function<void()> onClick,
                        bool active = false,
                        float radius = 8.f);

// 行内透明底悬停图标按钮（无背景色块，悬停仅前景从灰变深）
void renderRowInlineIconBtn(float box_sz,
                            DshIcon icon,
                            float icon_sz,
                            el::Color rest_col,
                            el::Color hover_col,
                            std::function<void()> onClick);

// 渲染快捷键键帽（深色 Tooltip 内 16px/18%白底，亮/暗按钮内 18px 柔底）
void renderShortcutKeycap(std::wstring_view shortcut, bool on_dark_tooltip = false);

// 紧凑无箭头深色 Tooltip（8px 圆角、3×7 内边距，支持右侧 16px 半透明亮底快捷键键帽）
void renderDshTooltip(std::wstring_view label,
                      el::Placement placement,
                      el::Slot child,
                      std::wstring_view shortcut = {},
                      int delay_ms = 500,
                      bool disabled = false);

// 通用复制反馈图标按钮（点击后短暂切换为绿勾并带安全 valid() 定时复位）
void renderCopyFeedbackIconBtn(const std::shared_ptr<AppController>& ctrl,
                               std::wstring text_to_copy,
                               std::wstring_view tip_copy,
                               std::wstring_view tip_copied,
                               float box_sz,
                               float icon_sz,
                               el::Color rest_col,
                               el::Color hover_col,
                               el::Color copied_col,
                               double feedback_sec = 1.2);

// 独立 Key 隔离的文件/目录右键菜单（远程 SSH 工作区自动隐藏本机资源管理器项）
void renderPathContextMenu(uint64_t key,
                           const std::shared_ptr<AppController>& ctrl,
                           std::wstring path_w,
                           bool is_dir,
                           el::Slot child);

// 独立 Key 隔离的网页链接右键菜单（打开链接 / 复制完整链接）
void renderUrlContextMenu(uint64_t key,
                          const std::shared_ptr<AppController>& ctrl,
                          std::wstring url_w,
                          el::Slot child);

}  // namespace dsh::ui
