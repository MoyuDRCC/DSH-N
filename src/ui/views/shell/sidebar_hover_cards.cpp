#include "ui/views/shell/sidebar_internal.h"

#include "base/utf.h"
#include "ui/widgets/view_common.h"

namespace dsh::ui {

namespace {

// 将紧凑相对时长格式化为 HoverCard 时间文案（非「刚刚/now」追加「前」/「 ago」）
std::wstring formatHoverCardRelativeTime(const std::shared_ptr<AppController>& ctrl,
                                         int64_t modified_ms) {
  const std::wstring age = ctrl->formatRelativeAge(modified_ms);
  if (age.empty()) return {};
  if (age == L"刚刚" || age == L"now") return age;
  return ctrl->isEnglish() ? (age + L" ago") : (age + L"前");
}

// 共享可点击/键盘复制的悬浮详情卡壳层：点击复制后原地切换「已复制」并锁定高度防抖动
void renderCopyableHoverCard(const std::shared_ptr<AppController>& ctrl,
                             std::wstring copy_text,
                             el::Slot body) {
  auto copied = el::ui::UseState(false);
  auto copy_gen = el::ui::UseState<uint64_t>(0u);
  auto content_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
  auto locked_h = el::ui::UseState<float>(52.f);

  if (copied.get()) {
    el::ui::Box(
        el::Mod()
            .fillMaxWidth()
            .minSize(0.f, std::max(36.f, locked_h.peek()))
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center),
        [&]() {
          el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
          cf.size = 14.f;
          cf.lineHeight = 20.f;
          cf.weight = 400;
          el::ui::TextProps cp{ctrl->tr(L"已复制", L"Copied"), el::Tk::kFontBase, el::Tk::kTooltipText};
          cp.fontSpec = &cf;
          el::ui::Text(cp);
        });
    return;
  }

  const bool copyable = !copy_text.empty();
  el::Modifier col_mod = el::Mod().fillMaxWidth().gapSize(8.f);
  if (copyable) col_mod.cursorShape(el::CursorShape::Hand);

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Column;
  spec.hitTestable = copyable;
  spec.focusable = copyable;
  if (copyable) {
    spec.onEvent = el::ui::makeActivatableHandler(
        [text = std::move(copy_text), copied, copy_gen, content_ref, locked_h]() mutable {
          el::Rect cr{};
          if (content_ref.peek().valid() && el::nodeRect(content_ref.peek(), &cr) && cr.h > 1.f) {
            locked_h.mutate() = cr.h;
          }
          el::platform().setClipboardText(text);
          const uint64_t next_gen = copy_gen.peek() + 1u;
          copy_gen.mutate() = next_gen;
          copied.set(true);
          el::postDelayed(1.0, [copied, copy_gen, next_gen]() mutable {
            if (!copied.valid() || !copy_gen.valid()) return;
            if (copy_gen.peek() == next_gen) copied.set(false);
          });
        });
  }
  content_ref.mutate() = el::Emit(spec, std::move(col_mod), std::move(body));
}

}  // namespace

void renderWorkspaceHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                     const WorkspaceGroup& group) {
  const std::wstring abbr_path = ctrl->formatAbbreviatedPath(group.path);
  const std::wstring created_str = ctrl->formatAbsoluteDateTime(group.created_ms);
  const el::TokenId sec_tok = hoverCardSecondaryToken();

  renderCopyableHoverCard(ctrl, group.path.empty() ? std::wstring{} : utf::utf8ToWide(group.path), [&]() {
    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
    tf.size = 14.f;
    tf.lineHeight = 20.f;
    tf.weight = 400;
    el::ui::TextProps tp{group.name, el::Tk::kFontBase, el::Tk::kTooltipText};
    tp.fontSpec = &tf;
    el::ui::Text(tp, el::Mod().fillMaxWidth());

    if (!abbr_path.empty()) {
      el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
      pf.size = 12.f;
      pf.lineHeight = 16.f;
      el::ui::TextProps pp{abbr_path, el::Tk::kFontBase, sec_tok};
      pp.fontSpec = &pf;
      el::ui::Text(pp, el::Mod().fillMaxWidth());
    }

    if (!created_str.empty()) {
      const std::wstring created_line =
          (ctrl->isEnglish() ? L"Created " : L"创建于 ") + created_str;
      el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
      cf.size = 12.f;
      cf.lineHeight = 16.f;
      el::ui::TextProps cp{created_line, el::Tk::kFontBase, sec_tok};
      cp.fontSpec = &cf;
      el::ui::Text(cp);
    }
  });
}

void renderSessionHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                   const DshPalette& pal,
                                   const SessionListRow& row,
                                   const ResolvedSessionStatus& st) {
  const std::wstring abbr_path = ctrl->formatAbbreviatedPath(row.cwd);
  const std::wstring rel_time = formatHoverCardRelativeTime(ctrl, row.modified_ms);
  const el::TokenId sec_tok = hoverCardSecondaryToken();
  const el::TokenId ter_tok = hoverCardTertiaryToken();

  renderCopyableHoverCard(ctrl, row.title, [&]() {
    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
    tf.size = 14.f;
    tf.lineHeight = 20.f;
    tf.weight = 400;
    el::ui::TextProps tp{row.title, el::Tk::kFontBase, el::Tk::kTooltipText};
    tp.fontSpec = &tf;
    el::ui::Text(tp, el::Mod().fillMaxWidth());

    if (!abbr_path.empty()) {
      el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
      pf.size = 12.f;
      pf.lineHeight = 16.f;
      el::ui::TextProps pp{abbr_path, el::Tk::kFontBase, sec_tok};
      pp.fontSpec = &pf;
          el::ui::Text(pp, el::Mod().fillMaxWidth());
        }

        if (!rel_time.empty()) {
          el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
          cf.size = 12.f;
          cf.lineHeight = 16.f;
          el::ui::TextProps cp{rel_time, el::Tk::kFontBase, sec_tok};
          cp.fontSpec = &cf;
          el::ui::Text(cp);
        }

        if (st.show_schedule_mark) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            renderDshIcon(DshIcon::CalendarClock, 13.f, el::Color(0xFFADB2B8u));
            el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
            sf.size = 12.f;
            sf.lineHeight = 20.f;
            el::ui::TextProps sp{ctrl->tr(L"关联自动化定时任务", L"Has scheduled automation"),
                                 el::Tk::kFontBase, ter_tok};
            sp.fontSpec = &sf;
            el::ui::Text(sp, el::Mod().growWeight(1.f));
          });
        }

        for (const auto& line : st.lines) {
          if (row.archived && (line.dot == SessionDotState::Idle || line.dot == SessionDotState::Done)) {
            continue;
          }
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            el::Color dot_col = el::Color(0xFF81858Cu);
            if (line.dot == SessionDotState::Ongoing) dot_col = el::Color(0xFFADB2B8u);
            else if (line.dot == SessionDotState::Warning) dot_col = pal.warning;
            else if (line.dot == SessionDotState::Done) dot_col = pal.done_dot;
            else if (line.dot == SessionDotState::Error) dot_col = pal.danger;
            renderStateDot(line.dot, dot_col, 10.f);

            el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
            sf.size = 12.f;
            sf.lineHeight = 20.f;
            el::ui::TextProps sp{line.label, el::Tk::kFontBase, ter_tok};
            sp.fontSpec = &sf;
            el::ui::Text(sp, el::Mod().growWeight(1.f));
          });
        }

        if (row.archived) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            renderDshIcon(DshIcon::ArchiveBox, 14.f, el::Color(0xFFADB2B8u));
            el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
            af.size = 12.f;
            af.lineHeight = 20.f;
            el::ui::TextProps ap{ctrl->tr(L"已归档", L"Archived"), el::Tk::kFontBase, ter_tok};
            ap.fontSpec = &af;
            el::ui::Text(ap);
          });
        }
      });
}

}  // namespace dsh::ui
