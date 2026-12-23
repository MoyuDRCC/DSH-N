#include "ui/views/chat/hero_controls_view.h"

#include "ui/views/chat/hero_whale_view.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

namespace {

// 空白首页登录态分时段欢迎语分类（对齐原版 HeroGreeting.tsx）
enum class HeroGreetingKind : uint8_t {
  None = 0,
  LateNight,
  Morning,
  CreateToday,
  DeepDive,
  WelcomeBack,
  Evening,
};

// 按设备本地时间采样欢迎语：秒数个位为 0/1/2 时以 30% 概率触发，再按时段与分钟选择对应文案
HeroGreetingKind sampleHeroGreetingNow() noexcept {
  const std::time_t now = std::time(nullptr);
  std::tm local_tm{};
#ifdef _WIN32
  if (localtime_s(&local_tm, &now) != 0) return HeroGreetingKind::None;
#else
  if (localtime_r(&now, &local_tm) == nullptr) return HeroGreetingKind::None;
#endif
  if (local_tm.tm_sec % 10 >= 3) return HeroGreetingKind::None;
  if (local_tm.tm_hour < 5) return HeroGreetingKind::LateNight;
  if (local_tm.tm_hour < 11) return HeroGreetingKind::Morning;
  if (local_tm.tm_hour < 18) {
    static constexpr HeroGreetingKind kDaytime[] = {
        HeroGreetingKind::CreateToday,
        HeroGreetingKind::DeepDive,
        HeroGreetingKind::WelcomeBack,
    };
    return kDaytime[static_cast<size_t>(local_tm.tm_min % 3)];
  }
  return HeroGreetingKind::Evening;
}

std::wstring_view heroGreetingText(const std::shared_ptr<AppController>& ctrl, HeroGreetingKind kind) {
  switch (kind) {
    case HeroGreetingKind::Morning:
      return ctrl->tr(L"早上好，带着好奇心出发吧", L"Good morning, let curiosity lead the way");
    case HeroGreetingKind::CreateToday:
      return ctrl->tr(L"今天想创造什么？", L"What do you want to create today?");
    case HeroGreetingKind::DeepDive:
      return ctrl->tr(L"开始深度求索吧", L"Time for a deep dive");
    case HeroGreetingKind::WelcomeBack:
      return ctrl->tr(L"欢迎回来，有新想法了吗？", L"Welcome back, got a new idea?");
    case HeroGreetingKind::Evening:
      return ctrl->tr(L"一起探索智能的边界", L"Let's explore the edges of intelligence");
    case HeroGreetingKind::LateNight:
      return ctrl->tr(L"夜深了，在想什么？", L"What's on your mind tonight?");
    case HeroGreetingKind::None:
      break;
  }
  return {};
}

bool isHeadlineSpace(wchar_t ch) noexcept {
  return ch == L' ' || ch == L'\t';
}

// 中文及常见全半角行首避头标点（不可独立落于折行行首）
bool isNoLineStartPunct(wchar_t ch) noexcept {
  switch (ch) {
    case L'，':
    case L'。':
    case L'？':
    case L'！':
    case L'、':
    case L'；':
    case L'：':
    case L'”':
    case L'’':
    case L'）':
    case L'】':
    case L'》':
    case L',':
    case L'.':
    case L'?':
    case L'!':
    case L';':
    case L':':
    case L')':
    case L']':
      return true;
    default:
      return false;
  }
}

// 中文前引号与左括号类避尾标点（保持与紧随字符同属一个不可拆单元）
bool isNoLineEndPunct(wchar_t ch) noexcept {
  switch (ch) {
    case L'“':
    case L'‘':
    case L'（':
    case L'【':
    case L'《':
      return true;
    default:
      return false;
  }
}

struct HeadlineSegment {
  size_t begin = 0;
  size_t end = 0;
};

// 统一将中英文混排标题切分为最小可断行单元：
// ASCII 连续词（含连字符、缩写撇号等）作为一个整体，CJK/全角字符按字切分，
// 避尾与避头标点自动吸附到相邻单元，确保两行平衡与三行以上贪心折行均不出现孤立行首标点。
std::vector<HeadlineSegment> segmentHeadlineForWrap(std::wstring_view text) {
  std::vector<HeadlineSegment> segs;
  const size_t n = text.size();
  size_t i = 0;
  auto isAsciiWordChar = [&](size_t idx) noexcept {
    const wchar_t c = text[idx];
    if (c < 0x0080) return !isHeadlineSpace(c);
    // 保留英文弯撇号缩略词（如 Let’s / What’s）为单个不可拆词
    return c == L'’' && idx + 1 < n && text[idx + 1] < 0x0080 && !isHeadlineSpace(text[idx + 1]);
  };
  while (i < n) {
    while (i < n && isHeadlineSpace(text[i])) ++i;
    if (i >= n) break;
    const size_t seg_start = i;
    while (i < n && isNoLineEndPunct(text[i])) ++i;
    if (i < n && !isHeadlineSpace(text[i])) {
      if (isAsciiWordChar(i)) {
        while (i < n && isAsciiWordChar(i)) ++i;
      } else if (text[i] >= 0xD800 && text[i] <= 0xDBFF && i + 1 < n) {
        i += 2;
      } else {
        ++i;
      }
    }
    while (i < n && isNoLineStartPunct(text[i])) ++i;
    segs.push_back({seg_start, i});
  }
  return segs;
}

// 窄窗标题平衡折行：优先寻找两行等宽最优断点，极窄时回退按单元贪心折行，配合居中 Column 实现近似 text-wrap: balance 效果
std::vector<std::wstring> wrapBalancedHeadlineLines(std::wstring_view text,
                                                    const el::FontSpec& font,
                                                    float max_w) {
  auto measureW = [&](std::wstring_view s) {
    return el::shaper().measure(std::wstring(s), font, el::kInfinity, false).width;
  };
  if (text.empty() || max_w <= 40.f || measureW(text) <= max_w) {
    return {std::wstring(text)};
  }

  const auto segs = segmentHeadlineForWrap(text);
  if (segs.size() <= 1) {
    return {std::wstring(text)};
  }
  auto sliceSegs = [&](size_t first, size_t last) -> std::wstring_view {
    return text.substr(segs[first].begin, segs[last].end - segs[first].begin);
  };

  // 优先平衡两行切分：最小化两行最大宽度，相近时偏好上行略宽
  float best_max_w = 1e9f;
  float best_lw = 0.f;
  float best_rw = 0.f;
  size_t best_split = 0;
  for (size_t k = 1; k < segs.size(); ++k) {
    const float lw = measureW(sliceSegs(0, k - 1));
    const float rw = measureW(sliceSegs(k, segs.size() - 1));
    const float pair_max = std::max(lw, rw);
    if (pair_max > max_w) continue;
    const bool better =
        (best_split == 0) || (pair_max < best_max_w - 0.5f) ||
        (std::fabs(pair_max - best_max_w) <= 0.5f && lw >= rw && best_lw < best_rw);
    if (better) {
      best_max_w = pair_max;
      best_lw = lw;
      best_rw = rw;
      best_split = k;
    }
  }
  if (best_split > 0) {
    return {
        std::wstring(sliceSegs(0, best_split - 1)),
        std::wstring(sliceSegs(best_split, segs.size() - 1)),
    };
  }

  // 极窄视口需要三行及以上时按不可拆单元贪心填满 max_w（行首避头标点已吸附到前序单元）
  std::vector<std::wstring> lines;
  size_t line_start = 0;
  for (size_t idx = 0; idx < segs.size(); ++idx) {
    if (idx > line_start && measureW(sliceSegs(line_start, idx)) > max_w) {
      lines.emplace_back(sliceSegs(line_start, idx - 1));
      line_start = idx;
    }
  }
  if (line_start < segs.size()) {
    lines.emplace_back(sliceSegs(line_start, segs.size() - 1));
  }
  return lines.empty() ? std::vector<std::wstring>{std::wstring(text)} : lines;
}

}  // namespace

void renderHeroHeadline(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  // 随空白首页挂载及会话切换序号采样一次分时段欢迎语：不随常规重绘跳变，再次点「新建会话」可自然重采样
  const HeroGreetingKind greeting =
      el::ui::UseMemo<HeroGreetingKind>(ctrl->sessionSwitchSeq(), []() { return sampleHeroGreetingNow(); });
  const bool signed_in = ctrl->accountSnapshot().signed_in;
  const std::wstring_view headline_text =
      (signed_in && greeting != HeroGreetingKind::None)
          ? heroGreetingText(ctrl, greeting)
          : ctrl->tr(L"探索未至之境", L"Into the Unknown");

  el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
  hf.size = 26.f;
  hf.lineHeight = 32.f;
  hf.weight = 500;

  el::FontSpec bf = el::Tok::font(el::Tk::kFontMono);
  bf.size = 12.f;
  bf.lineHeight = 18.f;
  bf.weight = 500;
  const std::wstring badge_text(ctrl->tr(L"预览版", L"Preview"));
  const float badge_text_w = std::ceil(el::shaper().measure(badge_text, bf, el::kInfinity, false).width);
  const float badge_total_w = badge_text_w + 15.f;  // 左右内边距 7*2 + 描边 0.5*2

  el::ui::PaintBoxProps badge_pb;
  badge_pb.measure = [badge_text_w](const el::Constraints&) -> el::Size { return {badge_text_w, 18.f}; };
  badge_pb.paint = [badge_text, bf, fg = pal.text_preview_badge](el::Canvas& cv, const el::Rect& r) {
    el::paintText(cv, badge_text, bf, r, fg, el::Align::Center, false, false);
  };

  auto emitPreviewBadge = [&]() {
    el::ui::Box(el::Mod().padding(0.f, 2.f, 0.f, 0.f), [&]() {
      el::ui::Box(
          el::Mod()
              .background(pal.bg_preview_badge)
              .border(pal.bg_hover, 0.5f)
              .radius(999.f)
              .padding(7.f, 1.f, 7.f, 0.f),
          [&]() { el::ui::PaintBox(badge_pb); });
    });
  };

  auto emitHeadlineLine = [&](std::wstring_view line) {
    el::ui::TextProps tp{line, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    tp.fontSpec = &hf;
    tp.wrap = false;
    el::ui::Text(tp);
  };

  const float pane_w = resolveCenterPaneWidth(ctrl);
  const float avail_w = std::min(resolveChatContentWidth(ctrl) + 32.f, std::max(280.f, pane_w - 32.f));
  const float title_w = std::ceil(el::shaper().measure(std::wstring(headline_text), hf, el::kInfinity, false).width);
  constexpr float kWhaleW = 34.f;
  constexpr float kWhaleGap = 10.f;
  constexpr float kBadgeGap = 7.f;

  // 三级居中自适应排版（对齐原版 HeroShell + HeroGreeting）：
  // 1) 宽窗单行：鲸鱼 + 标题 + Preview 角标同排居中；
  // 2) 中等窗宽：鲸鱼独立居上行，标题与角标同排居中；
  // 3) 窄窗/长欢迎语：鲸鱼居上行，标题居中平衡折行，Preview 角标独立居中居下，避免溢出或挤出边界。
  const bool fit_inline = (kWhaleW + kWhaleGap + title_w + kBadgeGap + badge_total_w <= avail_w - 4.f);
  const bool fit_title_and_badge = (title_w + kBadgeGap + badge_total_w <= avail_w - 4.f);

  // React 座位：conversation.hero.headline 与 conversation.hero.workspace.mark
  ctrl->uiPluginHost().renderSeat(pal, "conversation.hero.headline,conversation.hero.workspace.mark", 36.f);

  if (fit_inline) {
    el::ui::Key(0xD51501u, [&]() {
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .padding(0.f, 0.f, 0.f, 6.f)
              .gapSize(kWhaleGap)
              .alignItems(el::Align::Center)
              .justifyContent(el::Justify::Center),
          [&]() {
            renderHeroSwimmingWhaleLogo(ctrl, pal, kWhaleW, pal.text_primary);
            el::ui::Row(el::Mod().gapSize(kBadgeGap).alignItems(el::Align::Start), [&]() {
              emitHeadlineLine(headline_text);
              emitPreviewBadge();
            });
          });
    });
    return;
  }

  el::ui::Key(0xD51502u, [&]() {
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .padding(0.f, 0.f, 0.f, 6.f)
            .gapSize(12.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderHeroSwimmingWhaleLogo(ctrl, pal, kWhaleW, pal.text_primary);
          if (fit_title_and_badge) {
            el::ui::Row(el::Mod().gapSize(kBadgeGap).alignItems(el::Align::Start), [&]() {
              emitHeadlineLine(headline_text);
              emitPreviewBadge();
            });
          } else {
            const auto lines = wrapBalancedHeadlineLines(headline_text, hf, std::max(120.f, avail_w - 8.f));
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Center), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f).alignItems(el::Align::Center), [&]() {
                for (const auto& line : lines) emitHeadlineLine(line);
              });
              emitPreviewBadge();
            });
          }
        });
  });
}

}  // namespace dsh::ui
