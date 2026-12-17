#include "ui/views/chat/ptc_subcall_view.h"

#include "base/utf.h"
#include "ui/model/process_grouper.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/browser_action_row.h"
#include "ui/views/chat/chat_views.h"
#include "ui/views/chat/cua_action_row.h"
#include "ui/views/chat/tool_card_blocks.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace dsh::ui {

namespace {

struct DottedLinkVisual : el::VisualBase {
  el::Color line_color;
  float font_size = 13.f;
};

void drawDottedUnderline(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DottedLinkVisual*>(vp);
  if (v.bounds.w <= 2.f) return;
  const float y = std::floor(v.bounds.y + (v.bounds.h + v.font_size) * 0.5f + 1.5f);
  const float x_end = v.bounds.right();
  for (float x = v.bounds.x; x < x_end; x += 3.f) {
    cv.fillRect(el::Rect{x, y, 1.f, 1.f}, v.line_color);
  }
}

bool isCuaSubCall(const ToolSubCallView& sc) noexcept {
  return sc.name == L"computer_use" || sc.name == L"cua" || sc.card_type == "computer_use_screenshot";
}

}  // namespace

void renderToolSepDot(const DshPalette& pal) {
  el::ui::Box(el::Mod().fixedWidth(6.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center), [&]() {
    el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
  });
}

void renderToolVariantIcon(ToolVariant variant, float size, el::Color color) {
  switch (variant) {
    case ToolVariant::Read:     renderDshIcon(DshIcon::BrowseDoc, size, color); break;
    case ToolVariant::Search:   renderDshIcon(DshIcon::Search, size, color); break;
    case ToolVariant::Bash:     renderDshIcon(DshIcon::TerminalPrompt, size, color); break;
    case ToolVariant::Write:
    case ToolVariant::Edit:
    case ToolVariant::Patch:    renderDshIcon(DshIcon::EditPen, size, color); break;
    case ToolVariant::Code:     renderDshIcon(DshIcon::CodeHash, size, color); break;
    case ToolVariant::Todo:     renderDshIcon(DshIcon::Checklist, size, color); break;
    case ToolVariant::Question: renderDshIcon(DshIcon::HelpCircle, size, color); break;
    case ToolVariant::Image:    renderDshIcon(DshIcon::BrowseDoc, size, color); break;
    case ToolVariant::Subagent: renderDshIcon(DshIcon::BotPreset, size, color); break;
    case ToolVariant::Web:      renderDshIcon(DshIcon::GlobeBrowser, size, color); break;
    case ToolVariant::Generic:  renderDshIcon(DshIcon::Sparkle, size, color); break;
  }
}

void renderToolDottedLinkText(std::wstring_view text,
                              float font_size,
                              float line_h,
                              el::TokenId color_tok,
                              el::Color line_col,
                              std::function<void()> on_click,
                              float max_w) {
  auto vis = std::make_shared<DottedLinkVisual>();
  vis->line_color = line_col;
  vis->font_size = font_size;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Row;
  spec.visual = vis;
  spec.drawOver = drawDottedUnderline;
  spec.hitTestable = true;
  spec.onEvent = el::ui::makeClickHandler(std::move(on_click));
  el::Modifier mod =
      el::Mod().fixedHeight(line_h).alignItems(el::Align::Center).clipContent().cursorShape(el::CursorShape::Hand);
  if (max_w > 0.f) mod.maxSize(max_w, line_h);
  el::Emit(spec, std::move(mod), [&]() {
    el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
    ff.size = font_size;
    ff.weight = 400;
    ff.lineHeight = line_h;
    el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
    tp.fontSpec = &ff;
    tp.maxLines = 1;
    tp.ellipsis = true;
    tp.wrap = false;
    el::ui::Text(tp);
  });
}

void renderPtcSubCallsList(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal,
                           float body_fs,
                           float secondary_fs) {
  constexpr size_t kSubCallListLimit = 24;
  constexpr size_t kSubCallListInitial = 20;
  // 无条件分配 Hook 并以单一 Column 作为外层 Key(0x7002u) 的唯一根节点，确保增删子调用时槽位序稳定
  auto limit_st = el::ui::UseState<size_t>(kSubCallListInitial);
  if (item.sub_calls.empty()) return;
  const float delta = body_fs - 14.f;
  const size_t total = item.sub_calls.size();
  const size_t shown = (total > kSubCallListLimit) ? std::min(total, limit_st.get()) : total;
  const size_t omitted = total - shown;

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
  for (size_t i = 0; i < shown; ++i) {
    const auto& sc = item.sub_calls[i];
    el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
      auto sc_hover = el::ui::UseState(false);
      auto sc_open = el::ui::UseState(false);
      const bool open = sc_open.get();

      // Computer Use 与内置浏览器子调用各自独立 Key 隔离，复用紧凑动作行与截图灯箱
      const bool is_cua_sub = isCuaSubCall(sc);
      const bool is_br_sub = !is_cua_sub && (isBrowserActionToolName(sc.name) || sc.card_type == "browser_screenshot");
      if (is_cua_sub || is_br_sub) {
        el::ui::Key(is_cua_sub ? 0x435541535542ULL : 0x42524F535542ULL, [&]() {
          auto fnvMix = [](uint64_t h, std::string_view s) noexcept {
            for (unsigned char c : s) {
              h ^= static_cast<uint64_t>(c);
              h *= 1099511628211ULL;
            }
            h ^= 0xFFu;
            h *= 1099511628211ULL;
            return h;
          };
          const bool sub_interrupted = sc.interrupted || (item.interrupted && sc.running);
          uint64_t rev = 14695981039346656037ULL;
          rev = fnvMix(rev, sc.call_id);
          rev = fnvMix(rev, sc.args_utf8);
          rev = fnvMix(rev, sc.output_utf8);
          rev = fnvMix(rev, sc.card_type);
          rev = fnvMix(rev, sc.tool_meta_json);
          rev = fnvMix(rev, sc.image_attachment_id);
          rev ^= (sc.running ? 1ULL : 0ULL) | (sc.is_error ? 2ULL : 0ULL) | (sub_interrupted ? 4ULL : 0ULL);
          if (rev == 0) rev = 1;

          ChatDisplayItem synth;
          synth.stable_id = (item.stable_id * 131ULL) ^ static_cast<uint64_t>(i + 1);
          synth.revision = rev;
          synth.seq = item.seq;
          synth.call_id = sc.call_id;
          synth.tool_name = sc.name;
          synth.tool_variant = sc.variant;
          synth.tool_args_utf8 = sc.args_utf8;
          synth.tool_output_utf8 = sc.output_utf8;
          synth.tool_meta_json = sc.tool_meta_json;
          synth.tool_card_type = sc.card_type;
          synth.image_attachment_id = sc.image_attachment_id;
          synth.is_error = sc.is_error;
          synth.tool_done = !sc.running || sub_interrupted;
          synth.interrupted = sub_interrupted;
          synth.collapsed = !open;
          auto toggle_fn = [sc_open]() mutable { sc_open.set(!sc_open.peek()); };
          if (is_cua_sub) {
            renderCuaActionItem(ctrl, synth, pal, body_fs, secondary_fs, std::move(toggle_fn));
          } else {
            renderBrowserActionItem(ctrl, synth, pal, body_fs, secondary_fs, std::move(toggle_fn));
          }
        });
        return;
      }

      const bool hot = sc_hover.get();
      const bool sc_interrupted = sc.interrupted || (item.interrupted && sc.running);
      const bool sc_running = sc.running && !sc_interrupted && ctrl->isAgentRunning();
      const bool has_io = !sc.args_utf8.empty() || !sc.output_utf8.empty() || sc.hasToolMeta();
      const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;
      const el::TokenId title_tok = hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
      const el::TokenId summary_tok =
          sc.is_error ? el::Tk::kColorDanger : (sc_interrupted ? warnLabelToken() : title_tok);
      const std::wstring_view sc_title = localizeSubCallTitle(sc.name, ctrl->isEnglish());

      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(24.f + delta)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .clipContent()
                .cursorShape(has_io ? el::CursorShape::Hand : el::CursorShape::Arrow),
            makeHoverClickHandler(sc_hover, has_io, [sc_open]() mutable { sc_open.set(!sc_open.peek()); }),
            [&]() {
              const float ic_sz = 14.f + delta;
              renderCrossFadeSlotChevron(
                  has_io && (hot || open), open, ic_sz,
                  [v = sc.variant, ic_sz, fg]() { renderToolVariantIcon(v, ic_sz, fg); },
                  fg, false);

              const bool is_file_subcall =
                  !sc.file_path.empty() &&
                  (sc.variant == ToolVariant::Read || sc.variant == ToolVariant::Write ||
                   sc.variant == ToolVariant::Edit);

              if (sc_running) {
                std::wstring live_txt(sc_title);
                if (is_file_subcall) live_txt += L" · " + sc.file_path;
                else if (!sc.summary.empty()) live_txt += L" · " + sc.summary;
                el::ui::TextShimmerProps sh;
                sh.text = live_txt;
                sh.active = true;
                sh.fontSize = secondary_fs;
                sh.weight = 400;
                sh.baseColor = fg;
                sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
                el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
              } else {
                const float sc_lh = 24.f + delta;
                el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                nf.size = secondary_fs;
                nf.weight = 400;
                nf.lineHeight = sc_lh;
                const float sc_name_w = std::ceil(el::measureText(std::wstring(sc_title), nf, 1000.f, false).w) + 1.f;
                el::ui::TextProps np{sc_title, el::Tk::kFontBase, title_tok};
                np.fontSpec = &nf;
                np.wrap = false;
                el::ui::Text(np, el::Mod().fixedWidth(sc_name_w));

                if (is_file_subcall && !sc_interrupted) {
                  renderToolSepDot(pal);
                  const el::TokenId link_tok = sc.is_error ? el::Tk::kColorDanger : title_tok;
                  const el::Color link_col = sc.is_error ? pal.danger : fg;
                  const float link_max_w = std::max(120.f, resolveChatContentWidth(ctrl) - 160.f);
                  renderPathContextMenu(
                      0x7073637478ULL ^ (item.stable_id * 31ULL + i),
                      ctrl, sc.file_path, false, [&]() {
                        renderToolDottedLinkText(sc.file_path, secondary_fs, sc_lh, link_tok, link_col,
                                                 [ctrl, fp = sc.file_path]() { ctrl->openWorkspaceFileInDock(fp); }, link_max_w);
                      });
                } else if (sc_interrupted || !sc.summary.empty()) {
                  renderToolSepDot(pal);
                  const std::wstring disp_sum =
                      sc_interrupted ? std::wstring(ctrl->tr(L"已停止", L"Stopped")) : sc.summary;
                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = secondary_fs;
                  sf.lineHeight = sc_lh;
                  el::ui::TextProps sp{disp_sum, el::Tk::kFontBase, summary_tok};
                  sp.fontSpec = &sf;
                  sp.maxLines = 1;
                  sp.ellipsis = true;
                  el::ui::Text(sp, el::Mod().growWeight(1.f));
                }

                // PTC 子调用非零退出码徽章
                if (sc.variant == ToolVariant::Bash && !sc.output_utf8.empty()) {
                  const size_t ec_pos = sc.output_utf8.rfind("[exit code:");
                  if (ec_pos != std::string::npos) {
                    const size_t end_p = sc.output_utf8.find(']', ec_pos);
                    if (end_p != std::string::npos) {
                      try {
                        const int ec = std::stoi(sc.output_utf8.substr(ec_pos + 11, end_p - (ec_pos + 11)));
                        if (ec != 0) renderExitCodeBadge(ec, pal, ctrl->isEnglish());
                      } catch (...) {}
                    }
                  }
                }
              }
            });

        if (has_io) {
          renderAnimatedDisclosure(open, [&]() {
            el::ui::Box(el::Mod().fillMaxWidth().padding(4.f, 4.f, 0.f, 4.f), [&]() {
              const std::wstring aw = sc.args_utf8.empty() ? std::wstring{} : utf::utf8ToWide(sc.args_utf8);
              const std::wstring ow = sc.output_utf8.empty() ? std::wstring{} : utf::utf8ToWide(sc.output_utf8);
              ChatDisplayItem synth;
              synth.seq = item.seq;
              synth.call_id = sc.call_id;
              synth.stable_id = (item.stable_id * 131ULL) ^ static_cast<uint64_t>(i + 1);
              synth.tool_name = sc.name;
              synth.tool_variant = sc.variant;
              synth.tool_file_path = sc.file_path;
              synth.tool_args_utf8 = sc.args_utf8;
              synth.tool_output_utf8 = sc.output_utf8;
              synth.tool_meta_json = sc.tool_meta_json;
              synth.image_attachment_id = sc.image_attachment_id;
              synth.tool_card_type = sc.card_type;
              synth.is_error = sc.is_error;
              synth.interrupted = sc_interrupted;
              synth.tool_done = !sc.running || sc_interrupted;
              bool rendered_meta = false;
              if (synth.hasToolMeta()) {
                el::ui::Key(0x5053434D455441ULL, [&]() {
                  rendered_meta = ctrl->uiPluginHost().renderToolMetaCard(synth, pal);
                });
              }
              if (!rendered_meta) {
                // 各子调用展开分支独立挂 Key，避免流式结果回传切换视图时在同一 SlotGroup 发生 Hook 槽位错配
                if (sc.variant == ToolVariant::Bash) {
                  el::ui::Key(0x50534342415348ULL, [&]() { renderBashToolBlock(ctrl, synth, aw, ow, pal); });
                } else if (!sc.is_error && sc.variant == ToolVariant::Read && !ow.empty()) {
                  el::ui::Key(0x50534352454144ULL, [&]() { renderReadToolBlock(ctrl, synth, ow, pal); });
                } else if (sc.variant == ToolVariant::Search) {
                  el::ui::Key(0x50534353524348ULL, [&]() { (void)renderSearchToolBlock(ctrl, synth, ow, pal); });
                } else if (sc.variant == ToolVariant::Web) {
                  el::ui::Key(0x50534357454200ULL, [&]() { (void)renderWebToolBlock(ctrl, synth, aw, ow, pal, body_fs); });
                } else {
                  el::ui::Key(0x505343494F4344ULL, [&]() {
                    renderIoCardBlock(ctrl, aw, ow, sc.is_error, !sc.running && !sc_interrupted, pal);
                  });
                }
              }
            });
          });
        }
      });
    });
  }

  if (omitted > 0) {
    el::ui::Key(0x70FFu, [&]() {
      auto om_hover = el::ui::UseState(false);
      const bool hot = om_hover.get();
      const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;
      const el::TokenId txt_tok = hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
      const std::wstring lbl =
          ctrl->isEnglish()
              ? (L"Show more (" + std::to_wstring(omitted) + L" hidden)")
              : (L"显示更多（已折叠 " + std::to_wstring(omitted) + L" 项）");
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(24.f + delta)
              .gapSize(6.f)
              .alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          makeHoverClickHandler(om_hover, true, [limit_st]() mutable {
            limit_st.set(limit_st.peek() * 2);
          }),
          [&]() {
            const float lead_box = 16.f + delta;
            el::ui::Box(
                el::Mod().fixedWidth(lead_box).fixedHeight(lead_box)
                    .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                [&]() { renderDshIcon(DshIcon::MoreHorizontal, 14.f + delta, fg); });
            el::FontSpec of = el::Tok::font(el::Tk::kFontBase);
            of.size = secondary_fs;
            of.weight = 400;
            of.lineHeight = 24.f + delta;
            el::ui::TextProps op{lbl, el::Tk::kFontBase, txt_tok};
            op.fontSpec = &of;
            op.maxLines = 1;
            op.ellipsis = true;
            el::ui::Text(op, el::Mod().growWeight(1.f));
          });
    });
  }
  });
}

}  // namespace dsh::ui
