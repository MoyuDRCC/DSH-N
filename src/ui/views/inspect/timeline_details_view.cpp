#include "ui/views/inspect/timeline_views.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <cwctype>

namespace dsh::ui {
namespace {

uint64_t tdHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  return h;
}

void emitTxt(std::wstring_view txt,
             el::TokenId font,
             el::TokenId col,
             float sz,
             int weight = 400,
             bool tabular = false,
             int max_lines = 0,
             el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  fs.size = sz;
  fs.weight = weight;
  fs.lineHeight = 0.f;
  fs.tabularNums = tabular;
  el::ui::TextProps tp{txt, font, col};
  tp.fontSpec = &fs;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

// 圆角裁切左侧色条卡片（消除 12px 圆角容器内左侧色条直角溢出的毛刺，支持 hover 底色平滑过渡）
struct LeftAccentCardVisual : el::VisualBase {
  el::Color bg;
  el::Color hover_bg;
  el::Color border;
  el::Color accent;
  float border_w = 0.f;
  float accent_w = 3.f;
  float radius = 12.f;
};

void drawLeftAccentCard(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const LeftAccentCardVisual*>(vp);
  cv.pushRoundRectClip(v.bounds, v.radius);
  cv.fillRect(v.bounds, v.bg.mix(v.hover_bg, v.hoverT));
  if (v.accent_w > 0.f && v.accent.a() > 0) {
    cv.fillRect({v.bounds.x, v.bounds.y, v.accent_w, v.bounds.h}, v.accent);
  }
  cv.popClip();
  if (v.border_w > 0.f && v.border.a() > 0) {
    cv.strokeRoundRect(v.bounds, v.radius, v.border, v.border_w);
  }
}

std::wstring formatDateTimeShort(int64_t ms) {
  if (ms <= 0) return {};
  std::time_t tt = static_cast<std::time_t>(ms / 1000);
  std::time_t now_t = static_cast<std::time_t>(nowEpochMs() / 1000);
  std::tm lt{}, now_lt{};
#ifdef _WIN32
  localtime_s(&lt, &tt);
  localtime_s(&now_lt, &now_t);
#else
  localtime_r(&tt, &lt);
  localtime_r(&now_t, &now_lt);
#endif
  wchar_t buf[32]{};
  if (lt.tm_year != now_lt.tm_year) {
    std::swprintf(buf, std::size(buf), L"%04d/%02d/%02d %02d:%02d",
                  lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
  } else {
    std::swprintf(buf, std::size(buf), L"%02d/%02d %02d:%02d",
                  lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
  }
  return buf;
}

std::wstring trimWide(std::wstring_view s) {
  size_t b = 0;
  while (b < s.size() && std::iswspace(static_cast<wint_t>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::iswspace(static_cast<wint_t>(s[e - 1]))) --e;
  return std::wstring(s.substr(b, e - b));
}

std::wstring formatCountComma(size_t n) {
  std::wstring raw = std::to_wstring(n);
  if (raw.size() <= 3) return raw;
  std::wstring out;
  const size_t rem = raw.size() % 3;
  for (size_t i = 0; i < raw.size(); ++i) {
    if (i > 0 && (i % 3 == rem)) out.push_back(L',');
    out.push_back(raw[i]);
  }
  return out;
}

struct AnnotationBadgeSpec {
  std::wstring label;
  int tag_type = 0;
};

// 对齐原版 Annotations.tsx 7+2 种控制请求与普通讨论语义标签
AnnotationBadgeSpec resolveAnnotationBadge(const plugin::TimelineAnnotationEntry& a, bool en) {
  if (!a.control_action.empty()) {
    if (a.control_outcome == "applied") return {en ? L"Plan updated" : L"计划已更新", 1};
    if (a.control_outcome == "completed") return {en ? L"Completed" : L"已完成", 1};
    if (a.control_outcome == "unavailable") return {en ? L"Task no longer in the plan" : L"任务已不在计划中", 2};
    if (a.control_outcome == "answered") return {en ? L"Replied, state unchanged" : L"已回复，状态未变", 2};
    if (a.control_outcome == "superseded") return {en ? L"Replaced by a newer request" : L"已被新请求替代", 0};
    if (a.control_delivery == "unknown") return {en ? L"Delivery unconfirmed" : L"未确认送达", 2};
    return {en ? L"Awaiting confirmation" : L"等待确认", 4};
  }
  if (a.reply.empty()) return {en ? L"Awaiting reply" : L"待回复", 4};
  return {en ? L"Replied" : L"已回复", 1};
}

// 统一简洁可点击链接的 Markdown 渲染（对齐原版 Markdown.tsx，保持 1em=content_fs 字号与 1.5 行距）
void emitTimelineMarkdown(IUiHostBridge& bridge, std::string_view utf8_md) {
  if (utf8_md.empty()) return;
  const std::wstring md_w = utf::utf8ToWide(utf8_md);
  el::ui::MarkdownProps mp;
  mp.markdown = md_w;
  mp.fontSize = bridge.contentFontSizePx();
  mp.lineHeightScale = 1.5f;
  mp.blockGap = 6.f;
  mp.proseCleanStyle = true;
  mp.selectable = true;
  mp.enableGfm = true;
  mp.enableLatex = true;
  mp.locale = bridge.isEnglish() ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
  mp.onLinkClick = [&bridge](std::wstring_view url) { bridge.openLink(url); };
  el::ui::Markdown(mp, el::Mod().fillMaxWidth());
}

std::wstring formatDiscussionTargetTitle(const plugin::SessionTimelineView& view,
                                         const plugin::TimelineAnnotationEntry& a,
                                         bool en) {
  const std::wstring unavail = en ? L"Select a task or report from Timeline to open its details."
                                  : L"请在时间线中选择任务或报告，打开其详情";
  if (a.target_kind == "report") {
    for (const auto& r : view.reports) {
      if (r.id != a.target_id) continue;
      const int64_t period = (r.period_ms > 0) ? r.period_ms : std::max<int64_t>(60000, r.end_ms - r.start_ms);
      const std::wstring lvl_s = en
          ? (L"Level " + std::to_wstring(r.level + 1) + L" · " + formatTimelinePeriod(period, en))
          : (L"层级 " + std::to_wstring(r.level + 1) + L" · " + formatTimelinePeriod(period, en));
      return lvl_s + L": " + formatDateTimeShort(r.start_ms) + L" – " + formatDateTimeShort(r.end_ms);
    }
    return unavail;
  }
  const plugin::TimelineTreeView* tree = nullptr;
  for (const auto& tr : view.trees) {
    if (tr.id == a.tree_id) { tree = &tr; break; }
  }
  if (a.target_kind == "tree") {
    return (en ? L"Task Tree: " : L"任务树: ") + (tree ? utf::utf8ToWide(tree->title) : unavail);
  }
  std::wstring task_title = unavail;
  if (tree) {
    for (const auto& tk : tree->tasks) {
      if (tk.id == a.target_id) { task_title = utf::utf8ToWide(tk.title); break; }
    }
  }
  return (tree ? utf::utf8ToWide(tree->title) : std::wstring{}) + L" · " + task_title;
}

// 渲染讨论批注列表（对齐原版 Annotations.tsx：7+2 状态标签 + 简洁 Markdown + 绿边智能体回复）
void renderAnnotationsList(IUiHostBridge& bridge,
                           const std::vector<plugin::TimelineAnnotationEntry>& list,
                           bool english,
                           const DshPalette& pal,
                           bool show_heading = true,
                           const plugin::SessionTimelineView* ctx_view = nullptr) {
  const float fs = bridge.contentFontSizePx();
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    if (show_heading) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
        emitTxt(english ? L"Discussion" : L"讨论", el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs, 500);
        emitTxt(std::to_wstring(list.size()), el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f, 400, true);
      });
    }
    if (list.empty()) {
      emitTxt(english ? L"No discussions yet." : L"暂无讨论", el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f);
      return;
    }
    for (size_t i = 0; i < list.size(); ++i) {
      const auto& a = list[i];
      el::ui::Key(tdHash("tl_ann:" + a.id + ":" + std::to_string(i)), [&]() {
        el::ui::Column(
            el::Mod().fillMaxWidth().background(pal.bg_canvas).border(pal.border_card, 1.f)
                .radius(12.f).padding(12.f, 12.f).gapSize(8.f),
            [&]() {
              if (ctx_view) {
                const std::wstring target_lbl = formatDiscussionTargetTitle(*ctx_view, a, english);
                if (!target_lbl.empty()) {
                  emitTxt(target_lbl, el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs * 0.85f, 500, false, 2);
                }
              }

              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                emitTxt(!a.control_action.empty()
                            ? (english ? L"Your request" : L"你的请求")
                            : (english ? L"You" : L"你"),
                        el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs * 0.85f, 500);
                emitTxt(formatDateTimeShort(a.created_ms), el::Tk::kFontBase, el::Tk::kColorTextSecondary,
                        fs * 0.78f, 400, true, 1, el::Mod().growWeight(1.f));
                const AnnotationBadgeSpec badge = resolveAnnotationBadge(a, english);
                el::ui::TagProps stp;
                stp.text = badge.label;
                stp.size = el::ControlSize::Sm;
                stp.type = badge.tag_type;
                stp.effect = el::ui::TagEffect::Light;
                stp.round = true;
                stp.bordered = false;
                el::ui::Tag(stp);
              });

              if (!a.text.empty()) {
                emitTimelineMarkdown(bridge, a.text);
              }

              if (!a.reply.empty()) {
                auto rv = std::make_shared<LeftAccentCardVisual>();
                rv->bg = pal.success.withAlpha(0.05f);
                rv->hover_bg = rv->bg;
                rv->accent = pal.success;
                rv->accent_w = 2.f;
                rv->radius = 12.f;
                el::EmitSpec rs;
                rs.kind = el::ComponentKind::Box;
                rs.layout = el::LayoutKind::Column;
                rs.visual = rv;
                rs.draw = drawLeftAccentCard;
                el::Emit(rs, el::Mod().fillMaxWidth().padding(14.f, 10.f, 12.f, 10.f).gapSize(6.f), [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    emitTxt(english ? L"Agent" : L"智能体", el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs * 0.85f, 500);
                    emitTxt(formatDateTimeShort(a.replied_ms), el::Tk::kFontBase,
                            el::Tk::kColorTextSecondary, fs * 0.78f, 400, true);
                  });
                  emitTimelineMarkdown(bridge, a.reply);
                });
              }
            });
      });
    }
  });
}

// 批注编辑器（对齐原版 AnnotationEditor：按目标持久草稿/打开态/反馈 + autoFocus + 160ms 淡入 + UUID 幂等重试）
void renderAnnotationComposer(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::TimelineService>& svc,
                              const plugin::SessionTimelineView& view,
                              TimelineSessionUiState& ui,
                              const std::string& page_key,
                              const std::string& target_kind,
                              const std::string& tree_id,
                              const std::string& target_id,
                              const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  const float fs = bridge.contentFontSizePx();
  const std::string& sid = bridge.activeSessionId();
  auto& draft = ui.annotation_drafts[page_key];

  if (draft.open) {
    const bool has_non_ws = !trimWide(draft.text).empty();

    renderTimelineEnterFade(tdHash("tl_ann_ed:" + page_key), 160, [&]() {
      el::ui::Column(
          el::Mod().fillMaxWidth().background(pal.bg_elevated).border(pal.accent.withAlpha(0.55f), 1.f)
              .radius(12.f).padding(12.f, 12.f).gapSize(8.f),
          [&]() {
            emitTxt(en ? L"Discussion" : L"讨论",
                    el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f);
            el::ui::InputProps ip;
            ip.value = draft.text;
            ip.placeholder = en ? L"Describe an issue, ask a question, or request added work…"
                                : L"描述问题、提出疑问，或请求添加工作…";
            ip.multiline = true;
            ip.autoFocus = true;
            ip.onChange = [&ui, &bridge, page_key](std::wstring v) mutable {
              if (v.size() > 4000) v.resize(4000);
              auto& d = ui.annotation_drafts[page_key];
              d.text = std::move(v);
              d.pending_id.clear();
              d.feedback_msg.clear();
              bridge.requestRecompose();
            };
            el::ui::Input(ip, el::Mod().fillMaxWidth().minSize(0.f, 64.f).maxSize(10000.f, 180.f));

            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              emitTxt(formatCountComma(draft.text.size()) + L" / 4,000", el::Tk::kFontBase,
                      el::Tk::kColorTextSecondary, fs * 0.8f, 400, true, 1, el::Mod().growWeight(1.f));

              el::ui::ButtonProps can{en ? L"Cancel" : L"取消"};
              can.size = el::ControlSize::Sm;
              can.onClick = [&ui, &bridge, page_key]() mutable {
                ui.annotation_drafts[page_key] = TimelineAnnotationDraftState{};
                bridge.requestRecompose();
              };
              el::ui::Button(can);

              el::ui::ButtonProps save{en ? L"Send to agent" : L"发送给智能体"};
              save.size = el::ControlSize::Sm;
              save.type = el::ui::ButtonType::Primary;
              save.disabled = !has_non_ws;
              save.onClick = [&bridge, svc, view, &ui, sid, page_key, target_kind, tree_id, target_id, en]() mutable {
                auto& d = ui.annotation_drafts[page_key];
                const std::wstring trimmed_w = trimWide(d.text);
                if (trimmed_w.empty()) return;
                const std::string body = utf::wideToUtf8(trimmed_w);

                // 使用符合 RFC 4122 校验的 UUID 保持失败重试幂等，防止后端重复写入
                if (d.pending_id.empty()) {
                  d.pending_id = crypto::randomUuidV4();
                }
                const std::string aid = svc->addAnnotation(sid, target_kind, tree_id, target_id, body, d.pending_id);
                if (aid.empty()) {
                  d.feedback_err = true;
                  d.feedback_msg = en ? L"Could not confirm the save. Your draft is retained; check for a saved discussion before retrying."
                                      : L"未能确认是否保存，草稿已保留；重试前请先检查讨论列表";
                  bridge.requestRecompose();
                  return;
                }

                d.open = false;
                d.text.clear();
                d.pending_id.clear();

                // 若同 ID 讨论已有回复（幂等重试命中），不再重复向对话发送通知（对齐 actions.ts:189）
                bool already_replied = false;
                for (const auto& ex : view.annotations) {
                  if (ex.id == aid && !ex.reply.empty()) {
                    already_replied = true;
                    break;
                  }
                }

                // 组装与原版 actions.ts:191-199 严格对齐的结构化讨论消息（指令在前、用户留言独立换行置后）
                bool notified = true;
                if (!already_replied) {
                  const std::string header = en ? "Timeline · Discussion" : "时间线 · 讨论";
                  const std::string ctx = buildTimelineContextMessage(view, target_kind, tree_id, target_id, aid, en);
                  const std::string tail = en
                      ? "At a safe checkpoint, address the user's message. Save the outcome with timeline_reply using the reply reference, then continue ongoing work."
                      : "请在安全节点处理用户留言，使用回复引用通过 timeline_reply 保存结果，然后继续当前工作。";
                  const std::string msg_block = (en ? "User message:\n" : "用户留言:\n") + body;
                  notified = bridge.sendTimelineFollowUp(header + "\n\n" + ctx + "\n\n" + tail + "\n\n" + msg_block);
                }
                d.feedback_err = false;
                d.feedback_msg = notified
                    ? (en ? L"Discussion saved and posted to the conversation." : L"讨论已保存，并已作为一条消息发到对话里")
                    : (en ? L"Discussion saved. Notification was not confirmed; check the conversation."
                          : L"讨论已保存，但没能确认消息是否发到对话里。如果对话里没有这条消息，请直接在输入框里提醒智能体看讨论");
                bridge.requestRecompose();
              };
              el::ui::Button(save);
            });
          });
    });
  }

  if (!draft.feedback_msg.empty()) {
    const bool is_err = draft.feedback_err;
    if (is_err) {
      el::ui::Box(
          el::Mod().fillMaxWidth()
              .background(pal.danger.withAlpha(0.05f))
              .border(pal.danger.withAlpha(0.25f), 1.f)
              .radius(12.f).padding(12.f, 10.f),
          [&]() { emitTxt(draft.feedback_msg, el::Tk::kFontBase, el::Tk::kColorDanger, fs * 0.9f); });
    } else {
      emitTxt(draft.feedback_msg, el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f);
    }
  }
}

// 通用 2-3 卡指标条（支持权重 `?` 点击+悬停双触发提示与窄面板自动折行成 2+1，避免指标文字挤压）
void emitTaskMetricsGrid(const std::wstring& prog_val,
                         const std::wstring& weight_val,
                         bool show_units,
                         const std::wstring& units_val,
                         bool show_weight_help,
                         bool wide_three_col,
                         bool en,
                         float fs,
                         const DshPalette& pal) {
  auto emitCard = [&](std::wstring_view label, const std::wstring& val, bool with_help) {
    el::ui::Column(
        el::Mod().growWeight(1.f).background(pal.bg_surface).border(pal.border_l1, 0.5f)
            .radius(12.f).padding(12.f, 12.f).gapSize(6.f),
        [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(2.f).alignItems(el::Align::Center), [&]() {
            emitTxt(label, el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.8f);
            if (with_help) {
              const std::wstring hint = en
                  ? L"Relative effort among sibling tasks. The agent sets it; progress is computed from it."
                  : L"同一父任务下各任务的相对工作量，由智能体设定，用来计算进度";
              renderTimelineHelpIcon(hint, pal, 20.f, el::Placement::AboveCenter);
            }
          });
          emitTxt(val, el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs * 1.1f, 500, true);
        });
  };

  if (!show_units || wide_three_col) {
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).margin(el::Edges{0.f, 4.f}), [&]() {
      emitCard(en ? L"Progress" : L"进度", prog_val, false);
      emitCard(en ? L"Weight" : L"权重", weight_val, show_weight_help);
      if (show_units) emitCard(en ? L"Completed steps" : L"完成步数", units_val, false);
    });
  } else {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f).margin(el::Edges{0.f, 4.f}), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
        emitCard(en ? L"Progress" : L"进度", prog_val, false);
        emitCard(en ? L"Weight" : L"权重", weight_val, show_weight_help);
      });
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
        emitCard(en ? L"Completed steps" : L"完成步数", units_val, false);
      });
    });
  }
}

}  // namespace

// ---- 二级详情页（任务详情 + 报告详情，对齐原版 Details.tsx / ReportDetails.tsx / TaskHistory.tsx）----
void renderTimelineDetailPage(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::TimelineService>& svc,
                              const plugin::SessionTimelineView& view,
                              const plugin::TimelineSnapshot& snap,
                              TimelineSessionUiState& ui,
                              const TimelineDetailTarget& target,
                              std::function<void()> on_back,
                              std::function<void(const TimelineDetailTarget& next, float saved_scroll)> on_push,
                              const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  const float fs = bridge.contentFontSizePx();
  const std::string page_key = (target.kind == TimelineDetailTarget::Kind::Task ? "T:" : "R:") +
                               target.tree_id + ":" + target.item_id;

  // 按目标 Key 严格隔离每页的折叠态、编辑器反馈与操作栏状态，并在切换详情时提供 150ms 淡入
  el::ui::Key(tdHash("tl_det_page:" + page_key), [&]() {
    auto scroll_ref_box = el::ui::UseState(std::make_shared<el::NodeRef>());
    auto body_w_st = el::ui::UseState(340.f);

    auto emitBackHeader = [&](std::wstring_view title, el::Slot trailing) {
      el::ui::Row(
          el::Mod().fillMaxWidth().padding(10.f, 12.f, 16.f, 12.f).gapSize(8.f).alignItems(el::Align::Center),
          [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedWidth(30.f).fixedHeight(30.f).alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f,
                el::ui::makeClickHandler(on_back),
                [&]() { renderVecIcon(L"chevron-left", 18.f, pal.text_secondary); });
            emitTxt(title, el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs * 1.05f, 500, false, 2, el::Mod().growWeight(1.f));
            if (trailing) trailing();
          });
      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
    };

    auto wireDetailScroll = [&](el::NodeRef ref) {
      *scroll_ref_box.peek() = ref;
      float restore_y = -1.f;
      if (ui.pending_restore_scroll >= 0.f) {
        restore_y = ui.pending_restore_scroll;
        ui.pending_restore_scroll = -1.f;
      }
      el::detail::postAfterLayout([ref, restore_y, body_w_st]() mutable {
        el::Rect r{};
        if (el::nodeRect(ref, &r) && r.w > 1.f && std::abs(r.w - body_w_st.peek()) > 1.f) {
          body_w_st.set(r.w);
        }
        if (restore_y >= 0.f) el::setScrollOffset(ref, restore_y);
      });
    };

    renderTimelineEnterFade(tdHash("tl_det_fade:" + page_key), 150, [&]() {
      if (target.kind == TimelineDetailTarget::Kind::Report) {
        const plugin::TimelineReportEntry* rep = nullptr;
        for (const auto& r : view.reports) if (r.id == target.item_id) { rep = &r; break; }
        const bool kids_open = rep && ui.expanded_report_children.contains(rep->id);

        el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
          if (!rep) {
            emitBackHeader(en ? L"Details" : L"详情", {});
            el::ui::Box(el::Mod().padding(16.f, 16.f), [&]() {
              emitTxt(en ? L"Select a report to read its summary and explore included intervals."
                         : L"选择报告查看摘要，并逐层查看所含的时间段",
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f);
            });
            return;
          }

          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(3.f).background(timelineLevelColor(rep->level, pal)));
          emitBackHeader(
              (en ? (L"Report · Level " + std::to_wstring(rep->level + 1))
                  : (L"报告 · 层级 " + std::to_wstring(rep->level + 1))),
              [&]() {
                emitTxt(formatTimelineDuration(rep->end_ms - rep->start_ms, en),
                        el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f, 400, true);
              });

          const el::NodeRef sc_ref = el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 12.f).gapSize(12.f), [&]() {
              emitTxt(formatDateTimeShort(rep->start_ms) + L"  –  " + formatDateTimeShort(rep->end_ms),
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f, 400, true);

              const int64_t period_ms = (rep->period_ms > 0) ? rep->period_ms : 0;
              std::wstring meta = std::to_wstring(rep->tool_count) + (en ? L" tool calls" : L" 次工具调用");
              if (period_ms > 0) {
                meta += (en ? L" · Interval at the time: " : L" · 当时的报告间隔: ") + formatTimelinePeriod(period_ms, en);
              }
              if (rep->work_ms > 0 && rep->work_ms != period_ms) {
                meta += (en ? L" · Agent work time: " : L" · 其中智能体工作: ") + formatTimelineDuration(rep->work_ms, en);
              }
              emitTxt(meta, el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.8f);

              auto emitSection = [&](std::wstring_view heading, const std::vector<std::string>& lines, el::Color bar_col) {
                if (lines.empty()) return;
                el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 0.f).gapSize(6.f), [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    if (bar_col.a() > 0) {
                      el::ui::Box(el::Mod().fixedWidth(3.f).fixedHeight(14.f).radius(1.5f).background(bar_col));
                    }
                    emitTxt(heading, el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs, 500);
                  });
                  for (const auto& ln : lines) {
                    el::ui::Row(
                        el::Mod().fillMaxWidth().padding(8.f, 0.f, 0.f, 0.f).gapSize(6.f).alignItems(el::Align::Start),
                        [&]() {
                          emitTxt(L"•", el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs);
                          emitTxt(utf::utf8ToWide(ln), el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs,
                                  400, false, 0, el::Mod().growWeight(1.f));
                        });
                  }
                });
              };
              emitSection(en ? L"Progress" : L"进展", rep->highlights, el::Color(0u));
              emitSection(en ? L"Open questions" : L"待定事项", rep->uncertainties, pal.warning);
              emitSection(en ? L"Things you can do" : L"你可以做的事", rep->user_actions, pal.accent);

              if (!rep->children.empty()) {
                el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).margin(el::Edges{0.f, 4.f, 0.f, 0.f}).background(pal.border_l1));
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().minSize(0.f, 30.f).padding(6.f, 4.f).gapSize(6.f).alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([&ui, &bridge, rid = rep->id]() {
                      if (!ui.expanded_report_children.erase(rid)) {
                        ui.expanded_report_children.insert(rid);
                      }
                      bridge.requestRecompose();
                    }),
                    [&]() {
                      renderSpringChevron(kids_open, 12.f, pal.text_secondary, false);
                      emitTxt((en ? L"Included reports · " : L"包含的报告 · ") + std::to_wstring(rep->children.size()),
                              el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs, 500);
                    });
                renderAnimatedDisclosure(kids_open, [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                    for (const auto& cid : rep->children) {
                      for (const auto& ch : view.reports) {
                        if (ch.id != cid) continue;
                        const el::Color cc = timelineLevelColor(ch.level, pal);
                        const std::wstring ch_copy = utf::utf8ToWide(
                            !ch.highlights.empty() ? ch.highlights.front() : ch.summary);
                        // 圆角裁切左侧 3px 层级色竖条 + 层级圆点 + 摘要 + 时长 + 箭头（对齐 .timeline-report-link）
                        auto lv = std::make_shared<LeftAccentCardVisual>();
                        lv->bg = cc.withAlpha(0.06f);
                        lv->hover_bg = cc.withAlpha(0.12f);
                        lv->border = cc.withAlpha(0.30f);
                        lv->border_w = 0.5f;
                        lv->accent = cc;
                        lv->accent_w = 3.f;
                        lv->radius = 12.f;
                        el::EmitSpec ls;
                        ls.kind = el::ComponentKind::Box;
                        ls.layout = el::LayoutKind::Row;
                        ls.visual = lv;
                        ls.draw = drawLeftAccentCard;
                        ls.interactionPaint = el::InteractionPaintPolicy::Animated;
                        ls.hitTestable = true;
                        ls.onEvent = el::ui::makeClickHandler([on_push, scroll_ref_box, cid]() {
                          const float cur_sc = scroll_ref_box.peek()->valid()
                              ? el::nodeScrollOffset(*scroll_ref_box.peek()) : 0.f;
                          if (on_push) on_push({TimelineDetailTarget::Kind::Report, {}, cid}, cur_sc);
                        });
                        el::Emit(
                            ls,
                            el::Mod().fillMaxWidth().minSize(0.f, 38.f).padding(13.f, 8.f, 10.f, 8.f)
                                .gapSize(8.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                            [&]() {
                              el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).background(cc));
                              emitTxt(ch_copy, el::Tk::kFontBase, el::Tk::kColorTextPrimary,
                                      fs, 400, false, 1, el::Mod().growWeight(1.f));
                              emitTxt(formatTimelineDuration(ch.end_ms - ch.start_ms, en),
                                      el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.8f, 400, true);
                              renderVecIcon(L"chevron-right", 14.f, pal.text_secondary);
                            });
                        break;
                      }
                    }
                  });
                });
              }

              std::vector<plugin::TimelineAnnotationEntry> rep_anns;
              for (const auto& a : view.annotations) {
                if (a.target_kind == "report" && a.target_id == rep->id) rep_anns.push_back(a);
              }
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).margin(el::Edges{0.f, 8.f, 0.f, 4.f}).background(pal.border_l1));
              renderAnnotationsList(bridge, rep_anns, en, pal);
            });
          });
          wireDetailScroll(sc_ref);

          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
          el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 12.f).gapSize(8.f).background(pal.bg_canvas), [&]() {
            renderAnnotationComposer(bridge, svc, view, ui, page_key, "report", {}, rep->id, pal);
            const bool note_open = ui.annotation_drafts[page_key].open;
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fillMaxWidth().minSize(0.f, 40.f).padding(8.f, 8.f).gapSize(6.f).alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                note_open ? pal.accent.withAlpha(0.08f) : pal.bg_canvas, pal.bg_hover, 12.f,
                note_open ? pal.accent : pal.border_l1, 0.5f,
                el::ui::makeClickHandler([&ui, &bridge, page_key]() {
                  auto& d = ui.annotation_drafts[page_key];
                  d.open = !d.open;
                  bridge.requestRecompose();
                }),
                [&]() {
                  renderDshIcon(DshIcon::EditPen, 15.f, note_open ? pal.accent : pal.text_secondary);
                  emitTxt(en ? L"Discussion" : L"讨论", el::Tk::kFontBase,
                          note_open ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary, fs * 0.9f, 500);
                });
          });
        });
        return;
      }

      // ---- 任务二级详情页（对齐原版 Details.tsx + TaskActions.tsx + TaskHistory.tsx）----
      const plugin::TimelineTreeView* tree = nullptr;
      const plugin::TimelineTaskNode* task = nullptr;
      for (const auto& tr : view.trees) {
        if (tr.id == target.tree_id) {
          tree = &tr;
          for (const auto& t : tr.tasks) if (t.id == target.item_id) { task = &t; break; }
          break;
        }
      }

      auto hist_open = el::ui::UseState(false);

      el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
        if (!tree || !task) {
          emitBackHeader(en ? L"Details" : L"详情", {});
          el::ui::Box(el::Mod().padding(16.f, 16.f), [&]() {
            emitTxt(en ? L"Select a task or report from Timeline to open its details."
                       : L"请在时间线中选择任务或报告，打开其详情",
                    el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs);
          });
          return;
        }

        const TimelineNodeMeasure tm = timelineTaskMeasure(*task);
        const bool is_group = task->is_group;

        emitBackHeader(utf::utf8ToWide(task->title), [&]() {
          emitTimelineStatusTag(tm.status, en);
        });

        const el::NodeRef sc_ref = el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 12.f).gapSize(12.f), [&]() {
            emitTxt(utf::utf8ToWide(tree->title), el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f, 500);

            if (!task->description.empty()) emitTimelineMarkdown(bridge, task->description);
            if (!task->note.empty()) emitTimelineMarkdown(bridge, task->note);

            // 自适应指标网格（进度 / 权重 + ? 提示 / 完成步数）
            const bool wide_three = (body_w_st.get() >= 340.f);
            emitTaskMetricsGrid(
                formatTimelineProgressPct(tm.progress, snap.progress_decimals) + L"%",
                formatTimelineWeight(task->weight),
                !is_group,
                formatTimelineWeight(task->done_units) + L" / " + formatTimelineWeight(task->total_units),
                true, wide_three, en, fs, pal);

            if (!task->detail.empty()) emitTimelineMarkdown(bridge, task->detail);

            std::vector<plugin::TimelineAnnotationEntry> tk_anns;
            for (const auto& a : view.annotations) {
              if (a.target_kind == "task" && a.tree_id == tree->id && a.target_id == task->id) tk_anns.push_back(a);
            }
            el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).margin(el::Edges{0.f, 8.f, 0.f, 4.f}).background(pal.border_l1));
            renderAnnotationsList(bridge, tk_anns, en, pal);

            // 更改记录折叠区（对齐 TaskHistory.tsx：倒序修订卡 + 状态 Tag + 标题变更 + 2卡指标 + Markdown 明细）
            el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).margin(el::Edges{0.f, 8.f, 0.f, 0.f}).background(pal.border_card));
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().minSize(0.f, 30.f).padding(6.f, 4.f).gapSize(6.f).alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f,
                el::ui::makeClickHandler([hist_open]() mutable { hist_open.set(!hist_open.peek()); }),
                [&]() {
                  renderSpringChevron(hist_open.get(), 12.f, pal.text_secondary, false);
                  emitTxt(en ? L"Change history" : L"更改记录", el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs, 500);
                  el::ui::Box(
                      el::Mod().padding(5.f, 3.f).radius(5.f).background(pal.bg_surface),
                      [&]() {
                        emitTxt(std::to_wstring(task->history.size()), el::Tk::kFontBase,
                                el::Tk::kColorTextSecondary, fs * 0.75f, 500, true);
                      });
                });
            renderAnimatedDisclosure(hist_open.get(), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
                if (task->history.empty()) {
                  emitTxt(en ? L"No changes recorded." : L"暂无更改记录",
                          el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f);
                } else {
                  size_t rev_idx = task->history.size();
                  for (auto rit = task->history.rbegin(); rit != task->history.rend(); ++rit, --rev_idx) {
                    const auto& rev = *rit;
                    el::ui::Key(static_cast<uint64_t>(rev_idx), [&]() {
                      el::ui::Column(
                          el::Mod().fillMaxWidth().background(pal.bg_canvas).border(pal.border_card, 1.f)
                              .radius(12.f).padding(12.f, 12.f).gapSize(8.f),
                          [&]() {
                            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                              emitTxt(formatDateTimeShort(rev.at_ms), el::Tk::kFontBase, el::Tk::kColorTextSecondary,
                                      fs * 0.78f, 400, true, 1, el::Mod().growWeight(1.f));
                              emitTimelineStatusTag(rev.status, en);
                            });

                            if (!rev.title.empty() && rev.title != task->title) {
                              emitTxt(utf::utf8ToWide(rev.title), el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs, 500);
                            }

                            const std::wstring cur_pct = formatTimelineProgressPct(rev.progress, snap.progress_decimals);
                            std::wstring prog_str = cur_pct + L"%";
                            if (rev.previous_progress >= 0.0) {
                              const std::wstring prev_pct = formatTimelineProgressPct(rev.previous_progress, snap.progress_decimals);
                              if (prev_pct != cur_pct) prog_str = prev_pct + L"% → " + cur_pct + L"%";
                            }
                            emitTaskMetricsGrid(prog_str, formatTimelineWeight(rev.weight),
                                                false, {}, false, true, en, fs, pal);

                            if (!rev.description.empty()) emitTimelineMarkdown(bridge, rev.description);
                            if (!rev.note.empty()) emitTimelineMarkdown(bridge, rev.note);
                            if (!rev.details_preview.empty()) emitTimelineMarkdown(bridge, rev.details_preview);
                          });
                    });
                  }
                }
              });
            });
          });
        });
        wireDetailScroll(sc_ref);

        // 底部粘性操作栏：左右 16px 内边距与上方滚动内容严格对齐
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
        el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 12.f).gapSize(8.f).background(pal.bg_canvas), [&]() {
          renderAnnotationComposer(bridge, svc, view, ui, page_key, "task", tree->id, task->id, pal);
          const bool note_open = ui.annotation_drafts[page_key].open;
          renderTimelineTaskActionBar(
              bridge, svc, view, *tree, *task, tm.status, note_open,
              [&ui, &bridge, page_key]() {
                auto& d = ui.annotation_drafts[page_key];
                d.open = !d.open;
                bridge.requestRecompose();
              },
              pal);
        });
      });
    }, el::Mod().fillMaxSize());
  });
}

// ---- 底部可折叠讨论历史（对齐原版 DiscussionHistory：2px 顶分割线 + 完整目标描述 + 倒序展示）----
void renderTimelineDiscussionHistory(IUiHostBridge& bridge,
                                     const plugin::SessionTimelineView& view,
                                     TimelineSessionUiState& ui,
                                     bool english,
                                     const DshPalette& pal) {
  if (view.annotations.empty()) return;
  const float fs = bridge.contentFontSizePx();
  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 16.f, 0.f, 0.f).gapSize(10.f), [&]() {
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(2.f).background(pal.border_card));
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod().minSize(0.f, 30.f).padding(6.f, 4.f).gapSize(6.f).alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f,
        el::ui::makeClickHandler([&ui]() {
          ui.discussion_history_open = !ui.discussion_history_open;
          el::requestCompose();
        }),
        [&]() {
          renderSpringChevron(ui.discussion_history_open, 12.f, pal.text_secondary, false);
          emitTxt(english ? L"All discussions in this session" : L"本会话的全部讨论",
                  el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs, 500);
          el::ui::Box(
              el::Mod().padding(5.f, 3.f).radius(5.f).background(pal.bg_surface),
              [&]() {
                emitTxt(std::to_wstring(view.annotations.size()), el::Tk::kFontBase,
                        el::Tk::kColorTextSecondary, fs * 0.75f, 500, true);
              });
        });

    renderAnimatedDisclosure(ui.discussion_history_open, [&]() {
      std::vector<plugin::TimelineAnnotationEntry> rev(view.annotations.rbegin(), view.annotations.rend());
      std::stable_sort(rev.begin(), rev.end(),
                       [](const auto& a, const auto& b) { return a.created_ms > b.created_ms; });
      renderAnnotationsList(bridge, rev, english, pal, false, &view);
    });
  });
}

}  // namespace dsh::ui
