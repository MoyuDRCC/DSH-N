#include "ui/views/shell/account_notifications_view.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <functional>

namespace dsh::ui {

namespace {

struct NoticeDeckVisual : el::VisualBase {
  el::Color card_bg;
  el::Color back_bg;
  el::Color rim_col;
  int back_count = 0;  // 0..2 张后方露边卡
  float promote_t = 1.f;
  bool dark = false;
};

// 绘制原版牌堆层叠背卡与前景卡片阴影（translateY(-4px*d) + scaleX((252/260)^d)）
void drawNoticeDeckSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const NoticeDeckVisual*>(vp);
  constexpr float kRadius = 16.f;
  const el::Color black(0xFF000000u);

  // 晋升时（promote_t: 0 -> 1）背卡从更深槽位 (d + 1) 平滑前移落位至 d
  const int visible_back = std::clamp(v.back_count, 0, 2);
  for (int d = visible_back; d >= 1; --d) {
    const float eff_d = static_cast<float>(d) + (1.f - v.promote_t);
    const float scale_x = std::pow(252.f / 260.f, std::max(0.f, eff_d));
    const float bw = v.bounds.w * scale_x;
    const float bx = v.bounds.x + (v.bounds.w - bw) * 0.5f;
    const float by = v.bounds.y - 4.f * eff_d;
    const el::Rect br{bx, by, bw, v.bounds.h};
    cv.drawShadow(br, kRadius, 10.f, 0.f, 2.f, black.withAlpha(v.dark ? 0.20f : 0.05f));
    cv.fillRoundRect(br, kRadius, v.back_bg);
    cv.strokeRoundRect(br, kRadius, v.rim_col, 0.5f);
  }

  // 前景卡片（promote_t: 0 -> 1 时从 d=1 位置滑落到 d=0）
  const float front_shift_y = -4.f * (1.f - v.promote_t);
  const el::Rect fr{v.bounds.x, v.bounds.y + front_shift_y, v.bounds.w, v.bounds.h};
  cv.drawShadow(fr, kRadius, 16.f, 0.f, 4.f, black.withAlpha(v.dark ? 0.30f : 0.08f));
  cv.drawShadow(fr, kRadius, 4.f, 0.f, 1.f, black.withAlpha(v.dark ? 0.14f : 0.04f));
  cv.fillRoundRect(fr, kRadius, v.card_bg);
  cv.strokeRoundRect(fr, kRadius, v.rim_col, 0.5f);
}

// 严格解析 RFC 3339 / ISO-8601 带时区时间戳（支持 Z/z 与 ±HH:MM / ±HHMM / ±HH），非法后缀返回 nullopt 避免误判过期
std::optional<int64_t> parseIso8601TimestampMs(std::string_view raw) {
  if (raw.size() < 20) return std::nullopt;
  auto parseDigits = [&](size_t pos, size_t count, int& out) -> bool {
    if (pos + count > raw.size()) return false;
    int val = 0;
    for (size_t i = 0; i < count; ++i) {
      const char ch = raw[pos + i];
      if (ch < '0' || ch > '9') return false;
      val = val * 10 + (ch - '0');
    }
    out = val;
    return true;
  };
  int y = 0, mon = 0, d = 0, hh = 0, mm = 0, ss = 0;
  if (!parseDigits(0, 4, y) || raw[4] != '-' || !parseDigits(5, 2, mon) || raw[7] != '-' ||
      !parseDigits(8, 2, d) || (raw[10] != 'T' && raw[10] != 't') || !parseDigits(11, 2, hh) ||
      raw[13] != ':' || !parseDigits(14, 2, mm) || raw[16] != ':' || !parseDigits(17, 2, ss)) {
    return std::nullopt;
  }
  if (mon < 1 || mon > 12 || d < 1 || d > 31 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
    return std::nullopt;
  }
  std::tm tm_val{};
  tm_val.tm_year = y - 1900;
  tm_val.tm_mon = mon - 1;
  tm_val.tm_mday = d;
  tm_val.tm_hour = hh;
  tm_val.tm_min = mm;
  tm_val.tm_sec = std::min(ss, 59);
#ifdef _WIN32
  const std::time_t base_sec = _mkgmtime(&tm_val);
#else
  const std::time_t base_sec = timegm(&tm_val);
#endif
  if (base_sec == static_cast<std::time_t>(-1)) return std::nullopt;
  int64_t ms = static_cast<int64_t>(base_sec) * 1000LL;
  size_t pos = 19;
  if (pos < raw.size() && raw[pos] == '.') {
    ++pos;
    int frac = 0;
    int digits = 0;
    while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
      if (digits < 3) frac = frac * 10 + (raw[pos] - '0');
      ++digits;
      ++pos;
    }
    if (digits == 0) return std::nullopt;
    while (digits < 3) {
      frac *= 10;
      ++digits;
    }
    ms += frac;
  }
  if (pos >= raw.size()) return std::nullopt;
  if (raw[pos] == 'Z' || raw[pos] == 'z') {
    return (pos + 1 == raw.size()) ? std::optional<int64_t>(ms) : std::nullopt;
  }
  if (raw[pos] != '+' && raw[pos] != '-') return std::nullopt;
  const int sign = (raw[pos] == '+') ? 1 : -1;
  ++pos;
  int oh = 0, om = 0;
  if (!parseDigits(pos, 2, oh)) return std::nullopt;
  pos += 2;
  if (pos < raw.size()) {
    if (raw[pos] == ':') ++pos;
    if (!parseDigits(pos, 2, om)) return std::nullopt;
    pos += 2;
  }
  if (pos != raw.size() || oh > 23 || om > 59) return std::nullopt;
  ms -= static_cast<int64_t>(sign) * (oh * 3600LL + om * 60LL) * 1000LL;
  return ms;
}

}  // namespace

void renderAccountNotificationsStack(const std::shared_ptr<AppController>& ctrl,
                                     const DshPalette& pal) {
  // 独立 Key 隔离并前置 Hook，避免通知从空变非空时偏移后续槽位
  el::ui::Key(0x414E4F54ULL, [&]() {
    auto last_front_id = el::ui::UseState(std::string{});
    auto promo_anim = el::ui::UseMemo<std::shared_ptr<LocalSmoothTransition>>(
        1u, []() { return std::make_shared<LocalSmoothTransition>(); });
    auto promo_tick = el::ui::UseState<uint64_t>(0u);

    const auto& all_notices = ctrl->accountNotifications();
    const int64_t now_ms = nowEpochMs();
    std::vector<const account::AccountNotification*> notices;
    notices.reserve(all_notices.size());
    for (const auto& n : all_notices) {
      if (n.display_until.has_value() && !n.display_until->empty()) {
        if (auto until_ms = parseIso8601TimestampMs(*n.display_until); until_ms.has_value() && *until_ms <= now_ms) {
          continue;
        }
      }
      notices.push_back(&n);
    }
    if (notices.empty()) {
      last_front_id.mutate().clear();
      promo_anim->initialized = false;
      promo_anim->start_ms = -1.0;
      return;
    }

    const auto& front = *notices.front();
    const int back_count = std::min(2, static_cast<int>(notices.size()) - 1);

    // 顶卡切换时以局部 Scope + 60fps 局部 tick 驱动 250ms 晋升过渡
    if (last_front_id.peek() != front.id) {
      if (!last_front_id.peek().empty()) {
        promo_anim->initialized = true;
        promo_anim->value = 0.f;
        promo_anim->from = 0.f;
        promo_anim->target = 0.f;
      }
      last_front_id.mutate() = front.id;
    }

    el::ui::Scope([&]() {
      (void)promo_tick.get();
      const float promote_t = stepLocalSmoothTransition(promo_anim, 1.f, 250.0, promo_tick);

      const bool dark = ctrl->isDarkTheme();
      const el::Color icon_col = pal.accent;

      const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 800.f;
      const float body_max_h = std::max(96.f, win_h * 0.40f);
      const float deck_top_pad = 6.f + static_cast<float>(back_count) * 4.f;

      // 外层容器置 hitTestable = false，牌堆留白区域透传点击与滚轮至下方会话列表
      el::EmitSpec wrap_spec;
      wrap_spec.kind = el::ComponentKind::Box;
      wrap_spec.layout = el::LayoutKind::Stack;
      wrap_spec.hitTestable = false;
      el::Emit(
          wrap_spec,
          el::Mod().fillMaxWidth().padding(0.f, deck_top_pad, 0.f, 6.f).maxSize(280.f, 10000.f),
          [&]() {
            auto vis = std::make_shared<NoticeDeckVisual>();
            vis->card_bg = pal.bg_elevated;
            vis->back_bg = dark ? el::Color(0xFF252527u) : el::Color(0xFFF8F9FAu);
            vis->rim_col = dark ? el::Color(0xFFFFFFFFu).withAlpha(0.08f) : el::Color(0xFF000000u).withAlpha(0.06f);
            vis->back_count = back_count;
            vis->promote_t = promote_t;
            vis->dark = dark;

            el::EmitSpec card_spec;
            card_spec.kind = el::ComponentKind::Box;
            card_spec.layout = el::LayoutKind::Stack;
            card_spec.visual = vis;
            card_spec.draw = drawNoticeDeckSurface;
            card_spec.hitTestable = true;

            el::Modifier card_mod = el::Mod().fillMaxWidth();
            if (promote_t < 0.999f) {
              card_mod.opacity(0.85f + 0.15f * promote_t);
            }

            el::Emit(card_spec, std::move(card_mod), [&]() {
              el::Modifier content_mod = el::Mod().fillMaxWidth().padding(20.f).gapSize(10.f);
              if (promote_t < 0.999f) content_mod.translate(0.f, -4.f * (1.f - promote_t));
              el::ui::Column(std::move(content_mod), [&]() {
                el::ui::Row(
                    el::Mod().fillMaxWidth().gapSize(8.f).padding(0.f, 0.f, 18.f, 0.f).alignItems(el::Align::Center),
                    [&]() {
                      renderDshIcon(DshIcon::Bell, 14.f, icon_col);
                      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                      tf.size = 14.f;
                      tf.lineHeight = 22.f;
                      tf.weight = 500;
                      const std::wstring title_w = utf::utf8ToWide(front.title.empty() ? "Notice" : front.title);
                      el::ui::TextProps tp{title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &tf;
                      el::ui::Text(tp, el::Mod().growWeight(1.f));
                    });

                if (!front.body.empty()) {
                  renderBoundedScrollContainer(
                      body_max_h, false, pal.bg_elevated, 0.f, 0.f, 0.f,
                      [&]() {
                      el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                      mf.size = 14.f;
                      mf.lineHeight = 22.f;
                      const std::wstring body_w = utf::utf8ToWide(front.body);
                      el::ui::TextProps mp{body_w, el::Tk::kFontBase,
                                           el::Tk::kColorTextSecondary};
                      mp.fontSpec = &mf;
                      el::ui::Text(mp, el::Mod().fillMaxWidth());
                    });
              }

              if (!front.actions.empty() || notices.size() > 1) {
                el::ui::Row(
                    el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).justifyContent(el::Justify::End),
                    [&]() {
                      if (notices.size() > 1) {
                        el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                        cf.size = 11.f;
                        const std::wstring count_w = L"1 / " + std::to_wstring(notices.size());
                        el::ui::TextProps cp{count_w, el::Tk::kFontBase,
                                             el::Tk::kColorTextPlaceholder};
                        cp.fontSpec = &cf;
                        el::ui::Text(cp, el::Mod().growWeight(1.f));
                      }
                      for (const auto& act : front.actions) {
                        const std::wstring act_lbl =
                            act.label.empty() ? std::wstring(ctrl->tr(L"知道了", L"Dismiss"))
                                              : utf::utf8ToWide(act.label);
                        auto on_click = [ctrl, id = front.id, ttype = act.target_type, tname = act.target_name]() {
                          if (ttype == "app_route" && tname == "account") {
                            // 对齐原版 AccountNotifications.tsx：点击非 dismiss 动作上报 cta_clicked 且保留卡片不自动移除
                            ctrl->openSettings(SettingsSection::Account);
                            ctrl->reportAccountNotificationCtaClickedUi(id);
                          } else {
                            ctrl->dismissAccountNotificationUi(id);
                          }
                        };
                        if (act.style == "primary") {
                          renderHoverSurface(
                              el::LayoutKind::Row,
                              el::Mod()
                                  .fixedHeight(28.f)
                                  .padding(10.f, 0.f)
                                  .alignItems(el::Align::Center)
                                  .justifyContent(el::Justify::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              pal.btn_primary_fill, pal.btn_primary_hover, 8.f, el::Color(0u), 0.f,
                              el::ui::makeActivatableHandler(std::move(on_click)),
                              [&]() {
                                el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
                                af.size = 12.f;
                                af.weight = 500;
                                el::ui::TextProps ap{act_lbl, el::Tk::kFontBase, el::Tk::kColorBgPage};
                                ap.fontSpec = &af;
                                el::ui::Text(ap);
                              },
                              pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f),
                              true);
                        } else {
                          renderSecondaryOutlineBtn(pal, act_lbl, true, false, std::move(on_click));
                        }
                      }
                    });
              }
            });

            // 右上角 18×18 关闭按钮（top: 6px, right: 6px，对齐 AccountNotifications.module.css）
            {
              el::EmitSpec close_wrap;
              close_wrap.kind = el::ComponentKind::Box;
              close_wrap.layout = el::LayoutKind::Row;
              close_wrap.hitTestable = false;
              el::Emit(
                  close_wrap,
                  el::Mod().fillMaxWidth().padding(0.f, 6.f, 6.f, 0.f).justifyContent(el::Justify::End),
                  [&]() {
                    renderSmallIconBtn(
                        18.f, [&]() { renderDshIcon(DshIcon::WinClose, 9.f, pal.text_tertiary); },
                        [ctrl, id = front.id]() { ctrl->dismissAccountNotificationUi(id); }, false, 9.f);
                  });
            }
          });
        });
    });
  });
}

}  // namespace dsh::ui
