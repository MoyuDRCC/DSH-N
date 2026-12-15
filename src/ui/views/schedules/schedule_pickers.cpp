#include "ui/views/schedules/schedule_pickers.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/schedules/schedule_format.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <cwctype>

namespace dsh::ui {

namespace {

bool parseYmd(std::string_view s, int& y, int& m, int& d) {
  return s.size() >= 10 &&
         std::sscanf(std::string(s.substr(0, 10)).c_str(), "%d-%d-%d", &y, &m, &d) == 3 &&
         m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

bool parseHms(std::string_view s, int& h, int& m, int& sec) {
  h = 9;
  m = 0;
  sec = 0;
  if (s.size() >= 8) {
    return std::sscanf(std::string(s.substr(0, 8)).c_str(), "%d:%d:%d", &h, &m, &sec) == 3;
  }
  if (s.size() >= 5) {
    return std::sscanf(std::string(s.substr(0, 5)).c_str(), "%d:%d", &h, &m) == 2;
  }
  return false;
}

std::string formatYmd(int y, int m, int d) {
  char buf[20]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", y, m, d);
  return buf;
}

std::string formatTwoDigits(int v) {
  char buf[8]{};
  std::snprintf(buf, sizeof(buf), "%02d", v);
  return buf;
}

int daysInMonthCivil(int y, int m) {
  static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) return 29;
  return (m >= 1 && m <= 12) ? kDays[m - 1] : 30;
}

// 返回周一=0 .. 周日=6
int weekdayMon0(int y, int m, int d) {
  static constexpr int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  int yy = y;
  if (m < 3) yy -= 1;
  const int sun0 = (yy + yy / 4 - yy / 100 + yy / 400 + t[m - 1] + d) % 7;
  return (sun0 + 6) % 7;
}

std::wstring formatMonthHeading(int y, int m, bool en) {
  if (!en) {
    return std::to_wstring(y) + L" 年 " + std::to_wstring(m) + L" 月";
  }
  static constexpr const wchar_t* kMonths[] = {
      L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
      L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
  const wchar_t* mn = (m >= 1 && m <= 12) ? kMonths[m - 1] : L"";
  return std::wstring(mn) + L" " + std::to_wstring(y);
}

void todayLocalYmd(int& y, int& m, int& d) {
  const std::time_t now = std::time(nullptr);
  std::tm lt{};
#if defined(_WIN32)
  localtime_s(&lt, &now);
#else
  localtime_r(&now, &lt);
#endif
  y = lt.tm_year + 1900;
  m = lt.tm_mon + 1;
  d = lt.tm_mday;
}

}  // namespace

void renderScheduleText(std::wstring_view text,
                        float size,
                        int weight,
                        el::TokenId color_tok,
                        el::Modifier mod,
                        bool single_line,
                        el::TokenId font_tok) {
  el::FontSpec fs = el::Tok::font(font_tok);
  fs.size = size;
  fs.weight = weight;
  el::ui::TextProps tp{text, font_tok, color_tok};
  tp.fontSpec = &fs;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
    tp.wrap = false;
  }
  el::ui::Text(tp, std::move(mod));
}

void renderRuleSelectRow(uint64_t key,
                         const DshPalette& pal,
                         std::wstring_view label,
                         std::wstring_view display_value,
                         const std::string& current_value,
                         const std::vector<RuleSelectOption>& options,
                         float menu_width,
                         bool disabled,
                         std::function<void(std::string)> on_select) {
  el::ui::Key(key, [&]() {
    auto open_st = el::ui::UseState(false);
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());

    el::ui::PopoverProps pp;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.placement = el::Placement::BelowEnd;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 4.f;
    pp.paddingY = 4.f;
    pp.anchorMargin = 4.f;
    pp.autoClose = true;
    pp.width = menu_width;
    pp.disabled = disabled;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };
    pp.onOpenChange = [open_st](bool v) mutable { open_st.set(v); };

    el::ui::Popover(
        pp,
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fillMaxWidth()
                  .minSize(0.f, 40.f)
                  .padding(12.f, 6.f)
                  .gapSize(8.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
                  .opacity(disabled ? 0.55f : 1.f),
              open_st.get() ? pal.bg_hover : el::Color(0u),
              disabled ? el::Color(0u) : pal.bg_hover,
              8.f, el::Color(0u), 0.f, {},
              [&]() {
                renderScheduleText(label, 13.f, 400, el::Tk::kColorTextPrimary,
                                   el::Mod().minSize(0.f, 0.f));
                el::ui::Box(el::Mod().growWeight(1.f));
                el::ui::Row(
                    el::Mod().gapSize(5.f).alignItems(el::Align::Center).maxSize(220.f, 28.f),
                    [&]() {
                      renderScheduleText(display_value, 13.f, 400, el::Tk::kColorTextSecondary,
                                         el::Mod().minSize(0.f, 0.f));
                      renderAnimatedChevron(open_st.get(), 12.f, pal.text_tertiary);
                    });
              });
        },
        [&]() {
          const auto render_items = [&]() {
            for (size_t i = 0; i < options.size(); ++i) {
              const auto& opt = options[i];
              const bool sel = (opt.value == current_value);
              const bool rich = !opt.description.empty();
              el::ui::Key(0x52530000ULL + i, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fillMaxWidth()
                        .minSize(0.f, rich ? 44.f : 32.f)
                        .padding(10.f, rich ? 7.f : 5.f)
                        .gapSize(8.f)
                        .alignItems(rich ? el::Align::Start : el::Align::Center)
                        .cursorShape(opt.disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
                        .opacity(opt.disabled ? 0.45f : 1.f),
                    sel ? pal.bg_active : el::Color(0u),
                    opt.disabled ? el::Color(0u) : pal.bg_hover,
                    8.f, el::Color(0u), 0.f,
                    opt.disabled ? el::EventFn{}
                                 : el::ui::makeClickHandler([val = opt.value, on_select, hide_fn]() {
                                     if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                                     if (on_select) on_select(val);
                                   }),
                    [&]() {
                      el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                        renderScheduleText(opt.label, 13.f, sel ? 500 : 400,
                                           el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());
                        if (rich) {
                          renderScheduleText(opt.description, 11.5f, 400,
                                             el::Tk::kColorTextPlaceholder,
                                             el::Mod().fillMaxWidth(), false);
                        }
                      });
                      if (sel) {
                        el::ui::Box(el::Mod().padding(0.f, rich ? 3.f : 0.f, 0.f, 0.f), [&]() {
                          renderDshIcon(DshIcon::CheckMark, 13.f, pal.accent);
                        });
                      }
                    });
              });
            }
          };

          if (options.size() > 8u) {
            renderBoundedScrollContainer(280.f, true, pal.bg_elevated, 14.f, 2.f, 2.f, render_items);
          } else {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), render_items);
          }
        });
  });
}

void renderRuleStepper(uint64_t key,
                       const DshPalette& pal,
                       int value,
                       int min_val,
                       int max_val,
                       std::wstring_view suffix,
                       bool disabled,
                       std::function<void(int)> on_change) {
  el::ui::Key(key, [&]() {
    auto hover_st = el::ui::UseState(false);
    auto focus_st = el::ui::UseState(false);
    auto buf = el::ui::UseState(std::to_wstring(value));
    auto synced_val = el::ui::UseState(value);
    if (synced_val.peek() != value) {
      synced_val.mutate() = value;
      buf.mutate() = std::to_wstring(value);
    }

    auto commitVal = [min_val, max_val, on_change, buf, synced_val](int next) mutable {
      const int clamped = std::clamp(next, min_val, max_val);
      synced_val.mutate() = clamped;
      buf.set(std::to_wstring(clamped));
      if (on_change) on_change(clamped);
    };

    const bool show_arrows = (hover_st.get() || focus_st.get()) && !disabled;

    el::ui::Row(
        el::Mod()
            .fixedHeight(34.f)
            .padding(10.f, 0.f, 6.f, 0.f)
            .gapSize(4.f)
            .background(pal.bg_module_platform)
            .border(pal.border_hairline, 0.5f)
            .radius(8.f)
            .alignItems(el::Align::Center)
            .opacity(disabled ? 0.55f : 1.f),
        [hover_st](el::Event& ev) mutable {
          if (ev.type == el::EventType::PointerEnter) hover_st.set(true);
          else if (ev.type == el::EventType::PointerLeave) hover_st.set(false);
          return false;
        },
        [&]() {
          el::ui::InputProps ip;
          ip.value = buf.get();
          ip.size = el::ControlSize::Sm;
          ip.disabled = disabled;
          ip.borderless = true;
          ip.transparent = true;
          ip.focusRing = false;
          ip.padX = 0.f;
          ip.onFocus = [focus_st]() mutable { focus_st.set(true); };
          ip.onBlur = [focus_st, buf, synced_val]() mutable {
            focus_st.set(false);
            buf.set(std::to_wstring(synced_val.peek()));
          };
          ip.onChange = [buf, min_val, max_val, on_change, synced_val](std::wstring v) mutable {
            // 仅保留数字字符，即时生效有效数值
            std::wstring digits;
            for (wchar_t ch : v) {
              if (ch >= L'0' && ch <= L'9') digits.push_back(ch);
            }
            buf.set(digits);
            if (!digits.empty()) {
              try {
                const int parsed = std::clamp(std::stoi(digits), min_val, max_val);
                synced_val.mutate() = parsed;
                if (on_change) on_change(parsed);
              } catch (...) {
              }
            }
          };
          ip.onKeyDown = [value, commitVal](el::Event& ev) mutable -> bool {
            if (ev.vk == el::Key::kUp) {
              commitVal(value + 1);
              return true;
            }
            if (ev.vk == el::Key::kDown) {
              commitVal(value - 1);
              return true;
            }
            return false;
          };
          el::ui::Input(ip, el::Mod().fixedWidth(30.f));

          if (!suffix.empty()) {
            renderScheduleText(suffix, 12.5f, 400, el::Tk::kColorTextSecondary);
          }

          // 右侧微调上下箭头（悬停时显现，对齐原版 RuleStepper）
          el::ui::Column(
              el::Mod()
                  .fixedWidth(16.f)
                  .gapSize(1.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center)
                  .opacity(show_arrows ? 1.f : 0.f),
              [&]() {
                const bool can_up = !disabled && value < max_val;
                const bool can_dn = !disabled && value > min_val;
                renderHoverSurface(
                    el::LayoutKind::Stack,
                    el::Mod()
                        .fixedWidth(16.f)
                        .fixedHeight(12.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center)
                        .cursorShape(can_up ? el::CursorShape::Hand : el::CursorShape::Arrow)
                        .opacity(can_up ? 1.f : 0.35f),
                    el::Color(0u), can_up ? pal.bg_hover : el::Color(0u), 3.f, el::Color(0u), 0.f,
                    can_up ? el::ui::makeClickHandler([value, commitVal]() mutable { commitVal(value + 1); })
                           : el::EventFn{},
                    [&]() { renderDshIcon(DshIcon::ChevronUp, 9.f, pal.text_secondary); });
                renderHoverSurface(
                    el::LayoutKind::Stack,
                    el::Mod()
                        .fixedWidth(16.f)
                        .fixedHeight(12.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center)
                        .cursorShape(can_dn ? el::CursorShape::Hand : el::CursorShape::Arrow)
                        .opacity(can_dn ? 1.f : 0.35f),
                    el::Color(0u), can_dn ? pal.bg_hover : el::Color(0u), 3.f, el::Color(0u), 0.f,
                    can_dn ? el::ui::makeClickHandler([value, commitVal]() mutable { commitVal(value - 1); })
                           : el::EventFn{},
                    [&]() { renderDshIcon(DshIcon::ChevronDown, 9.f, pal.text_secondary); });
              });
        });
  });
}

void renderWeekdayRow(const DshPalette& pal,
                      const std::vector<int>& selected_days,
                      bool en,
                      bool disabled,
                      std::function<void(std::vector<int>)> on_change) {
  static constexpr const wchar_t* kZhDays[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};
  static constexpr const wchar_t* kEnDays[7] = {L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat", L"Sun"};

  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
    for (int d = 1; d <= 7; ++d) {
      const bool active = std::find(selected_days.begin(), selected_days.end(), d) != selected_days.end();
      const bool sole = active && selected_days.size() <= 1u;
      el::ui::Key(0x574400ULL + static_cast<uint64_t>(d), [&]() {
        renderHoverSurface(
            el::LayoutKind::Stack,
            el::Mod()
                .growWeight(1.f)
                .fixedHeight(30.f)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center)
                .cursorShape((disabled || sole) ? el::CursorShape::Arrow : el::CursorShape::Hand)
                .opacity(disabled ? 0.5f : 1.f),
            active ? pal.btn_primary_fill : pal.bg_module_platform,
            active ? pal.btn_primary_hover : (disabled ? pal.bg_module_platform : pal.bg_hover),
            8.f, active ? el::Color(0u) : pal.border_hairline, active ? 0.f : 0.5f,
            (disabled || sole)
                ? el::EventFn{}
                : el::ui::makeClickHandler([d, selected_days, active, on_change]() {
                    std::vector<int> next = selected_days;
                    if (active) {
                      next.erase(std::remove(next.begin(), next.end(), d), next.end());
                    } else {
                      next.push_back(d);
                    }
                    if (next.empty()) return;
                    std::sort(next.begin(), next.end());
                    next.erase(std::unique(next.begin(), next.end()), next.end());
                    if (on_change) on_change(std::move(next));
                  }),
            [&]() {
              renderScheduleText(en ? kEnDays[d - 1] : kZhDays[d - 1], 12.f, active ? 600 : 400,
                                 active ? el::Tk::kColorBgPage : el::Tk::kColorTextPrimary);
            });
      });
    }
  });
}

void renderDatePickerChip(uint64_t key,
                          const DshPalette& pal,
                          const std::string& value_ymd,
                          bool en,
                          bool disabled,
                          std::function<void(std::string)> on_change) {
  el::ui::Key(key, [&]() {
    int sel_y = 2026, sel_m = 1, sel_d = 1;
    todayLocalYmd(sel_y, sel_m, sel_d);
    const int today_y = sel_y, today_m = sel_m, today_d = sel_d;
    (void)parseYmd(value_ymd, sel_y, sel_m, sel_d);

    auto open_st = el::ui::UseState(false);
    auto view_ym = el::ui::UseState(sel_y * 12 + (sel_m - 1));
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());

    el::ui::PopoverProps pp;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.placement = el::Placement::BelowEnd;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 10.f;
    pp.paddingY = 10.f;
    pp.anchorMargin = 4.f;
    pp.autoClose = true;
    pp.width = 232.f;
    pp.disabled = disabled;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };
    pp.onOpenChange = [open_st, view_ym, sel_y, sel_m](bool v) mutable {
      open_st.set(v);
      if (v) view_ym.set(sel_y * 12 + (sel_m - 1));
    };

    el::ui::Popover(
        pp,
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fixedHeight(32.f)
                  .padding(10.f, 0.f)
                  .gapSize(6.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
                  .opacity(disabled ? 0.55f : 1.f),
              pal.bg_module_platform,
              disabled ? pal.bg_module_platform : pal.bg_hover,
              8.f, open_st.get() ? pal.accent : pal.border_hairline, open_st.get() ? 1.f : 0.5f,
              {},
              [&]() {
                renderScheduleText(utf::utf8ToWide(value_ymd.empty() ? formatYmd(sel_y, sel_m, sel_d) : value_ymd),
                                   12.5f, 400, el::Tk::kColorTextPrimary, {}, true, el::Tk::kFontMono);
                renderAnimatedChevron(open_st.get(), 11.f, pal.text_tertiary);
              });
        },
        [&]() {
          const int ym = view_ym.get();
          const int vy = ym / 12;
          const int vm = (ym % 12) + 1;
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            // 月份导航栏
            el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
              renderSmallIconBtn(
                  24.f, [&]() { renderDshIcon(DshIcon::ChevronLeft, 12.f, pal.text_secondary); },
                  [view_ym]() mutable { view_ym.set(view_ym.peek() - 1); });
              el::ui::Box(el::Mod().growWeight(1.f).alignItems(el::Align::Center), [&]() {
                renderScheduleText(formatMonthHeading(vy, vm, en), 13.f, 500, el::Tk::kColorTextPrimary);
              });
              renderSmallIconBtn(
                  24.f, [&]() { renderDshIcon(DshIcon::ChevronRight, 12.f, pal.text_secondary); },
                  [view_ym]() mutable { view_ym.set(view_ym.peek() + 1); });
            });

            // 周一为首列的星期表头
            static constexpr const wchar_t* kHdrZh[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};
            static constexpr const wchar_t* kHdrEn[7] = {L"Mo", L"Tu", L"We", L"Th", L"Fr", L"Sa", L"Su"};
            el::ui::Row(el::Mod().fillMaxWidth(), [&]() {
              for (int c = 0; c < 7; ++c) {
                el::ui::Box(el::Mod().growWeight(1.f).fixedHeight(22.f)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() {
                              renderScheduleText(en ? kHdrEn[c] : kHdrZh[c], 11.f, 500,
                                                 el::Tk::kColorTextPlaceholder);
                            });
              }
            });

            // 6 × 7 日历网格
            const int first_wd = weekdayMon0(vy, vm, 1);
            const int cur_days = daysInMonthCivil(vy, vm);
            const int prev_ym = ym - 1;
            const int prev_y = prev_ym / 12;
            const int prev_m = (prev_ym % 12) + 1;
            const int prev_days = daysInMonthCivil(prev_y, prev_m);
            const int next_ym = ym + 1;
            const int next_y = next_ym / 12;
            const int next_m = (next_ym % 12) + 1;

            el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
              for (int row = 0; row < 6; ++row) {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                  for (int col = 0; col < 7; ++col) {
                    const int cell = row * 7 + col - first_wd + 1;
                    int cy = vy, cm = vm, cd = cell;
                    bool in_month = true;
                    if (cell < 1) {
                      cy = prev_y;
                      cm = prev_m;
                      cd = prev_days + cell;
                      in_month = false;
                    } else if (cell > cur_days) {
                      cy = next_y;
                      cm = next_m;
                      cd = cell - cur_days;
                      in_month = false;
                    }
                    const bool is_sel = (cy == sel_y && cm == sel_m && cd == sel_d);
                    const bool is_today = (cy == today_y && cm == today_m && cd == today_d);
                    const std::string cell_ymd = formatYmd(cy, cm, cd);
                    el::ui::Key(0x43410000ULL + static_cast<uint64_t>(row * 7 + col), [&]() {
                      renderHoverSurface(
                          el::LayoutKind::Stack,
                          el::Mod()
                              .growWeight(1.f)
                              .fixedHeight(28.f)
                              .alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center)
                              .cursorShape(el::CursorShape::Hand),
                          is_sel ? pal.btn_primary_fill : el::Color(0u),
                          is_sel ? pal.btn_primary_hover : pal.bg_hover,
                          7.f,
                          (!is_sel && is_today) ? pal.border_selected : el::Color(0u),
                          (!is_sel && is_today) ? 1.f : 0.f,
                          el::ui::makeClickHandler([cell_ymd, on_change, hide_fn]() {
                            if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                            if (on_change) on_change(cell_ymd);
                          }),
                          [&]() {
                            const el::TokenId fg_tok = is_sel
                                                           ? el::Tk::kColorBgPage
                                                           : (in_month ? el::Tk::kColorTextPrimary
                                                                       : el::Tk::kColorTextPlaceholder);
                            renderScheduleText(std::to_wstring(cd), 12.f,
                                               (is_sel || is_today) ? 600 : 400, fg_tok);
                          });
                    });
                  }
                });
              }
            });
          });
        });
  });
}

void renderClockPickerChip(uint64_t key,
                           const DshPalette& pal,
                           const std::string& value_hms,
                           bool show_seconds,
                           bool en,
                           bool disabled,
                           std::function<void(std::string)> on_change) {
  el::ui::Key(key, [&]() {
    int h = 9, m = 0, s = 0;
    (void)parseHms(value_hms, h, m, s);
    h = std::clamp(h, 0, 23);
    m = std::clamp(m, 0, 59);
    s = std::clamp(s, 0, 59);

    auto open_st = el::ui::UseState(false);
    auto emitVal = [show_seconds, on_change](int nh, int nm, int ns) {
      if (!on_change) return;
      std::string out = formatTwoDigits(nh) + ":" + formatTwoDigits(nm);
      if (show_seconds) out += ":" + formatTwoDigits(ns);
      on_change(std::move(out));
    };

    const std::string display = show_seconds
                                    ? (formatTwoDigits(h) + ":" + formatTwoDigits(m) + ":" + formatTwoDigits(s))
                                    : (formatTwoDigits(h) + ":" + formatTwoDigits(m));

    el::ui::PopoverProps pp;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.placement = el::Placement::BelowEnd;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 6.f;
    pp.paddingY = 6.f;
    pp.anchorMargin = 4.f;
    pp.autoClose = true;
    pp.width = show_seconds ? 182.f : 124.f;
    pp.disabled = disabled;
    pp.onOpenChange = [open_st](bool v) mutable { open_st.set(v); };

    el::ui::Popover(
        pp,
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fixedHeight(32.f)
                  .padding(10.f, 0.f)
                  .gapSize(6.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
                  .opacity(disabled ? 0.55f : 1.f),
              pal.bg_module_platform,
              disabled ? pal.bg_module_platform : pal.bg_hover,
              8.f, open_st.get() ? pal.accent : pal.border_hairline, open_st.get() ? 1.f : 0.5f,
              {},
              [&]() {
                renderScheduleText(utf::utf8ToWide(display), 12.5f, 400, el::Tk::kColorTextPrimary,
                                   {}, true, el::Tk::kFontMono);
                renderAnimatedChevron(open_st.get(), 11.f, pal.text_tertiary);
              });
        },
        [&]() {
          auto renderColumn = [&](uint64_t col_key, std::wstring_view col_title, int max_count, int cur,
                                  std::function<void(int)> on_pick) {
            el::ui::Key(col_key, [&]() {
              el::ui::Column(el::Mod().fixedWidth(52.f).gapSize(4.f).alignItems(el::Align::Center), [&]() {
                renderScheduleText(col_title, 11.f, 500, el::Tk::kColorTextPlaceholder);
                renderBoundedScrollContainer(
                    200.f, true, pal.bg_elevated, 12.f, 2.f, 1.f,
                    [&]() {
                      for (int i = 0; i < max_count; ++i) {
                        const bool sel = (i == cur);
                        el::ui::Key(static_cast<uint64_t>(i), [&]() {
                          renderHoverSurface(
                              el::LayoutKind::Stack,
                              el::Mod()
                                  .fillMaxWidth()
                                  .fixedHeight(26.f)
                                  .alignItems(el::Align::Center)
                                  .justifyContent(el::Justify::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              sel ? pal.btn_primary_fill : el::Color(0u),
                              sel ? pal.btn_primary_hover : pal.bg_hover,
                              6.f, el::Color(0u), 0.f,
                              el::ui::makeClickHandler([i, on_pick]() {
                                if (on_pick) on_pick(i);
                              }),
                              [&]() {
                                renderScheduleText(
                                    utf::utf8ToWide(formatTwoDigits(i)), 12.f, sel ? 600 : 400,
                                    sel ? el::Tk::kColorBgPage : el::Tk::kColorTextPrimary,
                                    {}, true, el::Tk::kFontMono);
                              });
                        });
                      }
                    });
              });
            });
          };

          el::ui::Row(el::Mod().gapSize(4.f), [&]() {
            renderColumn(0x4801u, en ? L"Hr" : L"时", 24, h, [m, s, emitVal](int nh) { emitVal(nh, m, s); });
            renderColumn(0x4D02u, en ? L"Min" : L"分", 60, m, [h, s, emitVal](int nm) { emitVal(h, nm, s); });
            if (show_seconds) {
              renderColumn(0x5303u, en ? L"Sec" : L"秒", 60, s, [h, m, emitVal](int ns) { emitVal(h, m, ns); });
            }
          });
        });
  });
}

void renderTimeZonePickerRow(uint64_t key,
                             const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const std::string& current_tz,
                             bool disabled,
                             std::function<void(std::string)> on_select) {
  el::ui::Key(key, [&]() {
    const bool en = ctrl->isEnglish();
    const std::string sys_tz = agent::detectSystemIanaTimeZone();
    const std::string effective_tz = current_tz.empty() ? sys_tz : current_tz;
    const int64_t now_ms = nowEpochMs();

    auto open_st = el::ui::UseState(false);
    auto search_q = el::ui::UseState(std::wstring{});
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());

    const std::wstring cur_label = formatTimeZoneOptionLabel(effective_tz, sys_tz, now_ms, en, true);

    el::ui::PopoverProps pp;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.placement = el::Placement::BelowEnd;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 6.f;
    pp.paddingY = 6.f;
    pp.anchorMargin = 4.f;
    pp.autoClose = true;
    pp.width = 320.f;
    pp.disabled = disabled;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };
    pp.onOpenChange = [open_st, search_q](bool v) mutable {
      open_st.set(v);
      if (!v && !search_q.peek().empty()) search_q.set(L"");
    };

    el::ui::Popover(
        pp,
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fillMaxWidth()
                  .minSize(0.f, 40.f)
                  .padding(12.f, 6.f)
                  .gapSize(8.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
                  .opacity(disabled ? 0.55f : 1.f),
              open_st.get() ? pal.bg_hover : el::Color(0u),
              disabled ? el::Color(0u) : pal.bg_hover,
              8.f, el::Color(0u), 0.f, {},
              [&]() {
                renderScheduleText(ctrl->tr(L"时区", L"Time zone"), 13.f, 400, el::Tk::kColorTextPrimary);
                el::ui::Box(el::Mod().growWeight(1.f));
                el::ui::Row(
                    el::Mod().gapSize(5.f).alignItems(el::Align::Center).maxSize(240.f, 28.f),
                    [&]() {
                      renderScheduleText(cur_label, 12.5f, 400, el::Tk::kColorTextSecondary,
                                         el::Mod().minSize(0.f, 0.f));
                      renderAnimatedChevron(open_st.get(), 12.f, pal.text_tertiary);
                    });
              });
        },
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
            // 顶部搜索框
            el::ui::InputProps sp;
            sp.value = search_q.get();
            sp.placeholder = ctrl->tr(L"搜索时区，如 Asia/Shanghai 或 UTC+8", L"Search time zone…");
            sp.size = el::ControlSize::Sm;
            sp.onChange = [search_q](std::wstring v) mutable { search_q.set(std::move(v)); };
            el::ui::Input(sp, el::Mod().fillMaxWidth());

            const std::wstring q = search_q.get();
            const auto& all_zones = agent::listAvailableIanaTimeZones();
            const auto& recent = ctrl->recentScheduleTimeZones();

            // 按语言 + 系统时区 + 小时桶缓存全部 IANA 展示标签，避免弹窗每帧重算 428 次时区偏移
            struct TzLabelCache {
              bool en = false;
              std::string sys_tz;
              int64_t hour_bucket = -1;
              std::vector<std::wstring> labels;
            };
            static TzLabelCache s_tz_cache;
            const int64_t cur_hour_bucket = now_ms / 3600'000LL;
            if (s_tz_cache.en != en || s_tz_cache.sys_tz != sys_tz ||
                s_tz_cache.hour_bucket != cur_hour_bucket ||
                s_tz_cache.labels.size() != all_zones.size()) {
              s_tz_cache.en = en;
              s_tz_cache.sys_tz = sys_tz;
              s_tz_cache.hour_bucket = cur_hour_bucket;
              s_tz_cache.labels.clear();
              s_tz_cache.labels.reserve(all_zones.size());
              for (const auto& z : all_zones) {
                s_tz_cache.labels.push_back(formatTimeZoneOptionLabel(z, sys_tz, now_ms, en, true));
              }
            }

            auto renderTzOption = [&](uint64_t row_key, const std::string& tz_name,
                                      const std::wstring& lbl) {
              const bool sel = (tz_name == effective_tz);
              el::ui::Key(row_key, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fillMaxWidth()
                        .fixedHeight(30.f)
                        .padding(8.f, 0.f)
                        .gapSize(8.f)
                        .alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    sel ? pal.bg_active : el::Color(0u), pal.bg_hover,
                    6.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([ctrl, tz_name, on_select, hide_fn]() {
                      ctrl->rememberScheduleTimeZone(tz_name);
                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                      if (on_select) on_select(tz_name);
                    }),
                    [&]() {
                      renderScheduleText(lbl, 12.5f, sel ? 500 : 400, el::Tk::kColorTextPrimary,
                                         el::Mod().growWeight(1.f));
                      if (sel) renderDshIcon(DshIcon::CheckMark, 12.f, pal.accent);
                    });
              });
            };

            renderBoundedScrollContainer(
                320.f, true, pal.bg_elevated, 14.f, 2.f, 2.f,
                [&]() {
                  if (q.empty() && !recent.empty()) {
                    renderScheduleText(ctrl->tr(L"最近使用", L"Recent"), 11.f, 500,
                                       el::Tk::kColorTextPlaceholder, el::Mod().padding(8.f, 4.f, 8.f, 2.f));
                    for (size_t i = 0; i < recent.size(); ++i) {
                      renderTzOption(0x52450000ULL + i, recent[i],
                                     formatTimeZoneOptionLabel(recent[i], sys_tz, now_ms, en, true));
                    }
                    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f)
                                    .margin(el::Edges{4.f, 4.f, 4.f, 4.f})
                                    .background(pal.border_hairline));
                  }

                  size_t shown = 0;
                  for (size_t i = 0; i < all_zones.size(); ++i) {
                    const std::string& z = all_zones[i];
                    if (q.empty() &&
                        std::find(recent.begin(), recent.end(), z) != recent.end()) {
                      continue;
                    }
                    const std::wstring& lbl = s_tz_cache.labels[i];
                    if (!q.empty() && !containsInsensitiveW(lbl, q)) continue;
                    renderTzOption(0x545A0000ULL + i, z, lbl);
                    ++shown;
                  }
                  if (shown == 0) {
                    renderScheduleText(ctrl->tr(L"未找到匹配的时区", L"No matching time zones"),
                                       12.5f, 400, el::Tk::kColorTextPlaceholder,
                                       el::Mod().padding(10.f, 16.f));
                  }
                });
          });
        });
  });
}

}  // namespace dsh::ui
