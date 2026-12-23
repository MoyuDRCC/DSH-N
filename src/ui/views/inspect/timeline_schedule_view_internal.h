#pragma once

#include "ui/views/inspect/timeline_views.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <unordered_map>

namespace dsh::ui {
namespace timeline_schedule_detail {

constexpr int64_t kMinuteMs = 60000;
constexpr int64_t kHourMs = 3600000;
constexpr int64_t kDayMs = 86400000;
constexpr int64_t kHistoryMs = 7 * kDayMs;
constexpr float kRulerW = 52.f;
constexpr float kScrollbarW = 6.f;
constexpr float kMinColW = 48.f;

struct ScheduleHitBlock {
  el::Rect rect;  // 相对 PaintBox 本地坐标
  std::string report_id;
  int level = 0;
  bool needs_focus = false;
  int64_t start_ms = 0;
  int64_t end_ms = 0;
};

struct FitResult {
  double zoom = 0.0;
  double scroll_ms = 0.0;
};

struct ScheduleBlockSpan {
  std::string id;
  int level = 0;
  int64_t start_ms = 0;
  int64_t end_ms = 0;
};

struct ScheduleNavCtx {
  std::string sid;
  std::vector<ScheduleBlockSpan> blocks;
  std::vector<int64_t> spans;
  std::string last_received;
  int num_levels = 1;
  int64_t anchor = 0;
  int64_t live_anchor = 0;
  bool past_live_window = false;
  float viewport_h = 420.f;
  float content_fs = 13.f;
  double min_px_per_hour = 1.0;
  double total_h = 420.0;
  double cur_off = 0.0;
};

struct ReturnNowBtnVisual : el::VisualBase {
  el::Color bg;
  el::Color hover_bg;
  el::Color border;
  el::Color shadow;
};

uint64_t tsHash(std::string_view s) noexcept;
void emitTxt(std::wstring_view txt,
             el::TokenId font,
             el::TokenId col,
             float sz,
             int weight = 400,
             bool tabular = false,
             int max_lines = 0,
             el::Modifier mod = {},
             bool ellipsis = true);
std::wstring formatDateTimeShort(int64_t ms, bool include_sec = false);
std::wstring formatClockHHMM(int64_t ms);
std::wstring formatTickShort(int64_t ms, int64_t anchor_ms, double visible_ms);
double scaleAtZoom(double z, float viewport_h);
double zoomForPixels(double px_per_hour, float viewport_h);
int64_t chooseTickStepMs(double px_per_hour, float min_spacing_px);
void captureScheduleHistorySnapshot(TimelineSessionUiState& ui, const std::string& last_received);
void clearScheduleHistorySnapshot(TimelineSessionUiState& ui);
FitResult computeScheduleWindowFor(const ScheduleNavCtx& ctx,
                                   int lvl,
                                   const std::string& target_id,
                                   int64_t at,
                                   double near_ms);
void applyScheduleZoomAt(IUiHostBridge& bridge, const ScheduleNavCtx& ctx,
                         double next_zoom, double pointer_y, double base_off);
void applyScheduleFocusColumn(IUiHostBridge& bridge, const ScheduleNavCtx& ctx,
                              int lvl, const std::string& target_id);

struct ScheduleRuntime {
  std::vector<ScheduleHitBlock> hits;
  std::string hovered_id;
  bool hovered_needs_focus = false;
  std::string pressed_id;

  // 120ms 卡片悬停背景插值（纯绘制态，不触发组件树重组）
  std::unordered_map<std::string, float> block_hov_t;
  double last_paint_ms = 0.0;

  // 右侧 5px 原生风格竖向滚动条交互状态
  bool sb_hovered = false;
  bool sb_dragging = false;
  float sb_drag_start_y = 0.f;
  double sb_drag_start_off = 0.0;
  el::Rect sb_track_local{};
  el::Rect sb_thumb_local{};

  // 外层横向滚动节点引用与位置一次性恢复标志
  el::NodeRef hscroll_ref{};
  bool hscroll_restored = false;
};

std::array<float, 5> computeScheduleColumnWidths(float avail_w,
                                                 const std::array<float, 5>& weights,
                                                 int num_levels,
                                                 float min_col_w = kMinColW);
std::vector<int64_t> generateLocalTicks(int64_t top_ts, int64_t bot_ts, int64_t step_ms);
void drawCanvasText(el::Canvas& cv,
                    const std::wstring& text,
                    const el::Rect& box,
                    const el::FontSpec& font,
                    el::Color color,
                    bool wrap,
                    bool ellipsis,
                    int max_lines = 0,
                    bool center_h = false,
                    bool center_v = false);
void drawReturnNowBtn(const void* vp, el::Canvas& cv);
el::Color colorMixSrgb(el::Color c1, float w1, el::Color c2) noexcept;
el::Color scheduleLevelColor(int level, bool dark, const DshPalette& pal) noexcept;
void drawScheduleFrameOver(const void* vp, el::Canvas& cv);

struct ScheduleFrameVisual : el::VisualBase {
  el::Color border;
  float header_h = 38.f;
  float radius = 12.f;
};

}  // namespace timeline_schedule_detail
}  // namespace dsh::ui
