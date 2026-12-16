#pragma once

#include "el/ui.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace dsh::ui {

enum class SessionDotState : uint8_t {
  Idle = 0,
  Ongoing = 1,
  Warning = 2,
  Done = 3,
  Error = 4,
};

// 测量子树真实高度并执行平滑高度+透明度开合过渡（自动按调用点隔离钩子槽位，首帧零闪跳）
void renderAnimatedDisclosure(bool open,
                              el::Slot content,
                              int open_ms = 165,
                              int close_ms = 125,
                              el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

enum class DshIcon : uint8_t;

// 基于物理弹簧的平滑旋转折叠箭头（线框尖括号，自动隔离钩子槽位）
void renderSpringChevron(bool expanded,
                         float size,
                         el::Color color,
                         bool right_when_closed = true,
                         el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 100ms 静息图标 ↔ 悬停/展开折叠箭头交叉淡入淡出（对齐原版 DisclosureRow / ChatGroupSeat）
void renderCrossFadeIconChevron(bool show_chevron,
                                bool expanded,
                                DshIcon resting_icon,
                                float icon_size,
                                el::Color resting_color,
                                el::Color chevron_color,
                                bool right_when_closed = false,
                                el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 支持任意矢量/自定义图标插槽的 100ms 静息图标 ↔ 折叠箭头交叉淡换
void renderCrossFadeSlotChevron(bool show_chevron,
                                bool expanded,
                                float icon_size,
                                el::Slot resting_icon_slot,
                                el::Color chevron_color,
                                bool right_when_closed = false,
                                el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 实心三角旋转折叠箭头（对齐原版工作区行 150ms EaseInOut 0°↔90° 旋转）
void renderTriangleChevron(bool expanded,
                           float size,
                           el::Color color,
                           el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 带进退场透明度与微位移过渡的浮层容器（退场动画结束后自动卸载节点）
void renderPresenceFadeSlide(bool visible,
                             float slide_y_px,
                             el::Modifier mod,
                             el::Slot content,
                             int enter_ms = 160,
                             int exit_ms = 110,
                             el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

struct SlidingTabItem {
  int key = 0;
  std::wstring_view label;
  std::wstring_view badge{};
  bool show_badge = false;
};

// 底线弹簧滑动的分段标签栏（纯绘制期平移指示器，零布局重排，支持可选圆角计数徽章）
void renderSlidingUnderlineTabs(const std::vector<SlidingTabItem>& tabs,
                                int active_key,
                                el::Color accent_color,
                                float height_px,
                                float gap_px,
                                float font_size,
                                std::function<void(int)> on_select,
                                el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 时间线页面/控件轻量入场淡入（opacity 0.65 → 1.0，减弱动效时瞬时落位）
void renderTimelineEnterFade(uint64_t key,
                             int duration_ms,
                             el::Slot content,
                             el::Modifier mod = {});

// 状态圆点（active=true 时在绘制期叠加柔和呼吸光晕，零 compose、静态会话零重绘）
void renderStatusPulseDot(float diameter,
                          el::Color color,
                          bool active);

// 原版 StateDot：Ongoing 默认 14px（1.5s 全局同相旋转+呼吸弧长双层环，纯绘制期推进），其余状态默认 10px 槽内 6px 实心圆核
void renderStateDot(SessionDotState state,
                    el::Color color,
                    float box_size = 0.f,
                    el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 悬停溢出标题单向匀速跑马灯（30px/s 滑至末尾停留，边缘可选 12px 渐变遮罩，移出立即复位）
void renderHoverMarqueeText(std::wstring_view text,
                            const el::FontSpec& font,
                            el::TokenId color_tok,
                            bool hovered,
                            el::Modifier mod = {},
                            el::Color fade_bg = el::Color(0u),
                            el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

// 搜索加载中的 2s 呼吸脉冲双行骨架占位（纯绘制期推进，零 compose）
void renderSearchSkeletonRow(el::Color skeleton_color);

// 绘制期节流续帧句柄：配合 usePaintTick / schedulePaintTick 跨重组持久复用，按固定帧率局部标脏，滚出视口自动停帧
struct PaintTick {
  bool armed = false;
  el::Rect dirty{};
};

std::shared_ptr<PaintTick> usePaintTick(el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

void schedulePaintTick(const std::shared_ptr<PaintTick>& tick,
                       const el::Rect& local_rect,
                       float pad_px = 2.f,
                       double interval_sec = 1.0 / 30.0);

// 局部 Scope 60fps 缓动状态机（仅刷新绑定 tick 所在局部 Scope，不触发全局 requestCompose）
struct LocalSmoothTransition {
  double start_ms = -1.0;
  float from = 0.f;
  float target = 0.f;
  float value = 0.f;
  bool initialized = false;
  bool armed = false;
};

float stepLocalSmoothTransition(const std::shared_ptr<LocalSmoothTransition>& st,
                                float target,
                                double duration_ms,
                                el::State<uint64_t> tick);

// 拖拽排序插入位置指示线（供列表内容层 drawOver 直接绘制，左侧小尖角 + 2px 主题色横线，零布局跳动）
void paintDropInsertionLine(el::Canvas& cv, float x, float w, float cy, el::Color accent_color);

}  // namespace dsh::ui
