#include "ui/views/schedules/schedule_delivery_history.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/schedules/schedule_pickers.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <unordered_set>

namespace dsh::ui {

namespace {

const SessionListRow* findSessionForHistory(const std::shared_ptr<AppController>& ctrl,
                                            std::string_view sid) {
  if (sid.empty()) return nullptr;
  for (const auto& s : ctrl->sessions()) {
    if (s.id == sid) return &s;
  }
  return nullptr;
}

}  // namespace

void renderScheduleNoticeBanner(const DshPalette& pal,
                                el::Color accent_col,
                                std::wstring_view text,
                                std::wstring_view action_label,
                                std::function<void()> on_action) {
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .padding(12.f, 9.f)
          .gapSize(8.f)
          .background(accent_col.withAlpha(0.11f))
          .border(accent_col.withAlpha(0.28f), 0.5f)
          .radius(10.f)
          .alignItems(el::Align::Center),
      [&]() {
        renderDshIcon(DshIcon::InfoCircle, 14.f, accent_col);
        renderScheduleText(text, 12.f, 400, el::Tk::kColorTextPrimary,
                           el::Mod().growWeight(1.f), false);
        if (!action_label.empty() && on_action) {
          renderSecondaryOutlineBtn(pal, action_label, true, false, std::move(on_action));
        }
      });
}

void renderScheduleDeliveryHistory(const std::shared_ptr<AppController>& ctrl,
                                   const DshPalette& pal,
                                   const ScheduledItemView& task,
                                   ScheduleDraftEntry& entry,
                                   el::State<bool> retention_info_open) {
  const bool en = ctrl->isEnglish();
  const std::string rule_tz = recordRuleTimeZone(task);

  // 首次进入或任务 updated_at 变化时刷新首页 20 条记录
  if (!entry.history_loaded || entry.history_synced_updated_at != task.updated_at_iso) {
    entry.history_loaded = true;
    entry.history_synced_updated_at = task.updated_at_iso;
    if (auto page = ctrl->loadScheduleDeliveryHistory(task.id, 20, {})) {
      entry.history_records = std::move(page.value().records);
      entry.history_has_more = page.value().next_before.has_value();
      entry.history_pruned = page.value().earlier_records_pruned;
      entry.history_unavailable = page.value().earlier_records_unavailable;
    } else {
      entry.history_records.clear();
      entry.history_has_more = false;
    }
  }

  el::ui::Column(el::Mod().fillMaxWidth().padding(20.f, 16.f).gapSize(0.f), [&]() {
    if (entry.history_records.empty()) {
      el::ui::Column(
          el::Mod()
              .fillMaxWidth()
              .padding(0.f, 48.f)
              .gapSize(8.f)
              .alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(DshIcon::CalendarClock, 24.f, pal.text_muted);
            renderScheduleText(ctrl->tr(L"暂无任务运行记录", L"No delivery records yet"),
                               13.f, 400, el::Tk::kColorTextPlaceholder);
          });
      return;
    }

    for (size_t i = 0; i < entry.history_records.size(); ++i) {
      const auto& rec = entry.history_records[i];
      const bool is_last = (i + 1 == entry.history_records.size());
      const std::string item_key = !rec.message_id.empty()
                                       ? rec.message_id
                                       : (rec.scheduled_at + ":" + std::to_string(i));
      // 对齐原版 DeliveryHistory.tsx：优先按计划触发点 scheduled_at 格式化时间轴
      const std::wstring ts_label = formatDeliveryTimestamp(
          !rec.scheduled_at.empty() ? rec.scheduled_at : rec.delivered_at, rule_tz, en);
      const std::wstring prompt_w = utf::utf8ToWide(rec.prompt);
      const bool long_prompt = (prompt_w.size() > 96u || prompt_w.find(L'\n') != std::wstring::npos);
      const bool expanded = entry.expanded_prompts.contains(item_key);

      const auto* srow = findSessionForHistory(ctrl, rec.target_session_id);
      const bool session_available = (srow != nullptr && !srow->archived);
      const std::wstring sess_title =
          (srow && !srow->title.empty()) ? srow->title
                                         : std::wstring(ctrl->tr(L"查看会话", L"Open session"));

      el::ui::Key(std::hash<std::string>{}("dh:" + item_key), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Stretch), [&]() {
          // 左侧 16px 时钟节点 + 竖向发丝连线
          el::ui::Column(
              el::Mod().fixedWidth(18.f).alignItems(el::Align::Center),
              [&]() {
                el::ui::Box(el::Mod().fixedHeight(3.f));
                renderDshIcon(DshIcon::CalendarClock, 15.f, pal.text_tertiary);
                if (!is_last) {
                  el::ui::PaintBoxProps line;
                  line.paint = [col = pal.border_hairline](el::Canvas& cv, const el::Rect& r) {
                    const float cx = r.x + r.w * 0.5f;
                    cv.drawLine({cx, r.y + 4.f}, {cx, r.bottom()}, col, 0.75f);
                  };
                  el::ui::PaintBox(line, el::Mod().fixedWidth(2.f).growWeight(1.f).minSize(0.f, 16.f));
                }
              });

          // 右侧时间戳、目标会话跳转与指令快照
          el::ui::Column(
              el::Mod().growWeight(1.f).padding(0.f, 0.f, 0.f, is_last ? 8.f : 18.f).gapSize(4.f),
              [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  renderScheduleText(ts_label, 12.f, 500, el::Tk::kColorTextSecondary,
                                     {}, true, el::Tk::kFontMono);
                  el::ui::Box(el::Mod().growWeight(1.f));
                  if (!rec.target_session_id.empty()) {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod()
                            .fixedHeight(22.f)
                            .padding(6.f, 0.f)
                            .gapSize(3.f)
                            .maxSize(180.f, 22.f)
                            .alignItems(el::Align::Center)
                            .cursorShape(session_available ? el::CursorShape::Hand : el::CursorShape::Arrow)
                            .opacity(session_available ? 1.f : 0.45f),
                        el::Color(0u), session_available ? pal.bg_hover : el::Color(0u),
                        6.f, el::Color(0u), 0.f,
                        session_available
                            ? el::ui::makeClickHandler([ctrl, sid = rec.target_session_id]() {
                                ctrl->setActivePage(MainPage::Chat);
                                ctrl->selectSession(sid);
                              })
                            : el::EventFn{},
                        [&]() {
                          renderScheduleText(sess_title, 12.f, 400,
                                             session_available ? el::Tk::kColorPrimary
                                                               : el::Tk::kColorTextPlaceholder,
                                             el::Mod().minSize(0.f, 0.f));
                          if (session_available) {
                            renderDshIcon(DshIcon::ChevronRight, 10.f, pal.accent);
                          }
                        });
                  }
                });

                if (!prompt_w.empty()) {
                  el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                  pf.size = 12.5f;
                  pf.lineHeight = 18.5f;
                  el::ui::TextProps pp{prompt_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  pp.fontSpec = &pf;
                  pp.wrap = true;
                  if (long_prompt && !expanded) {
                    pp.maxLines = 2;
                    pp.ellipsis = true;
                  }
                  el::ui::Text(pp, el::Mod().fillMaxWidth());

                  if (long_prompt) {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fixedHeight(20.f).padding(2.f, 0.f).alignItems(el::Align::Center)
                            .cursorShape(el::CursorShape::Hand),
                        el::Color(0u), pal.bg_hover, 4.f, el::Color(0u), 0.f,
                        el::ui::makeClickHandler([ctrl, tid = task.id, item_key, expanded]() {
                          auto& e = ctrl->scheduleDraftStore().entry(tid);
                          if (expanded) e.expanded_prompts.erase(item_key);
                          else e.expanded_prompts.insert(item_key);
                          ctrl->requestRecompose();
                        }),
                        [&]() {
                          renderScheduleText(expanded ? ctrl->tr(L"收起", L"Show less")
                                                      : ctrl->tr(L"展开", L"Show more"),
                                             11.5f, 500, el::Tk::kColorTextSecondary);
                        });
                  }
                }
              });
        });
      });
    }

    if (entry.history_has_more && !entry.history_records.empty()) {
      el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 8.f).alignItems(el::Align::Center), [&]() {
        renderSecondaryOutlineBtn(
            pal, ctrl->tr(L"加载更多", L"Load more"), true, false,
            [ctrl, tid = task.id]() {
              auto& e = ctrl->scheduleDraftStore().entry(tid);
              if (e.history_records.empty()) return;
              const std::string cursor = e.history_records.back().message_id;
              if (cursor.empty()) {
                e.history_has_more = false;
                ctrl->requestRecompose();
                return;
              }
              if (auto page = ctrl->loadScheduleDeliveryHistory(tid, 20, cursor)) {
                std::unordered_set<std::string> seen;
                for (const auto& existing : e.history_records) {
                  if (!existing.message_id.empty()) seen.insert(existing.message_id);
                }
                for (auto& rec : page.value().records) {
                  if (!rec.message_id.empty() && !seen.insert(rec.message_id).second) continue;
                  e.history_records.push_back(std::move(rec));
                }
                e.history_has_more = page.value().next_before.has_value();
                e.history_pruned = page.value().earlier_records_pruned;
                e.history_unavailable = page.value().earlier_records_unavailable;
                ctrl->requestRecompose();
              }
            });
      });
    }

    // 仅在加载至末尾（无更多分页）时展示保留期裁剪提示
    if (!entry.history_has_more && (entry.history_pruned || entry.history_unavailable)) {
      el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 12.f, 0.f, 4.f).gapSize(6.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center),
                    [&]() {
                      renderScheduleText(
                          entry.history_pruned
                              ? ctrl->tr(L"更早的运行记录已清理", L"Earlier records were pruned")
                              : ctrl->tr(L"更早的运行记录不可用", L"Earlier records are unavailable"),
                          11.5f, 400, el::Tk::kColorTextPlaceholder);
                      renderSmallIconBtn(
                          20.f,
                          [&]() { renderDshIcon(DshIcon::InfoCircle, 12.f, pal.text_tertiary); },
                          [retention_info_open]() mutable {
                            retention_info_open.set(!retention_info_open.peek());
                          });
                    });
        if (retention_info_open.get()) {
          const int days = task.retention_days > 0 ? task.retention_days : 30;
          const int recs = task.retention_records > 0 ? task.retention_records : 200;
          const std::wstring info =
              en ? (L"Keeps up to " + std::to_wstring(recs) + L" records within the last " +
                    std::to_wstring(days) + L" days.")
                 : (L"系统保留最近 " + std::to_wstring(days) + L" 天内最多 " +
                    std::to_wstring(recs) + L" 条运行记录。");
          renderScheduleNoticeBanner(pal, pal.text_secondary, info);
        }
      });
    }
  });
}

}  // namespace dsh::ui
