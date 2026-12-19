#include "ui/views/chat/ptc_subcall_view.h"

#include "base/utf.h"
#include "ui/model/process_grouper.h"
#include "ui/model/tool_card_projector.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/browser_action_row.h"
#include "ui/views/chat/chat_views.h"
#include "ui/views/chat/cua_action_row.h"
#include "ui/views/chat/tool_card_blocks.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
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

// 对齐原版 ToolRow errorSummary：取结果正文第一行，空行时回退行摘要
std::wstring firstErrorLine(const ToolSubCallView& sc) {
  std::string_view text = sc.output_utf8;
  while (!text.empty()) {
    const size_t nl = text.find('\n');
    std::string_view line = text.substr(0, nl == std::string_view::npos ? text.size() : nl);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
    size_t lead = 0;
    while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t')) ++lead;
    line.remove_prefix(lead);
    if (!line.empty()) return utf::utf8ToWide(line);
    if (nl == std::string_view::npos) break;
    text.remove_prefix(nl + 1);
  }
  return sc.summary.empty() ? sc.file_path : sc.summary;
}

// 输出型卡片子调用：原版对 parentCallId 隐藏结构化卡片，只保留原始 OUT 文本
bool isOutputOnlyVariant(ToolVariant v) noexcept {
  return v == ToolVariant::Read || v == ToolVariant::Write || v == ToolVariant::Edit ||
         v == ToolVariant::Patch || v == ToolVariant::Search || v == ToolVariant::Web ||
         v == ToolVariant::Image;
}

void renderSummaryText(const std::shared_ptr<AppController>& ctrl,
                       const std::wstring& text,
                       float fs,
                       float lh,
                       el::TokenId tok,
                       el::Color color,
                       bool shimmer,
                       el::Modifier mod) {
  if (shimmer) {
    el::ui::TextShimmerProps sp;
    sp.text = text;
    sp.active = true;
    sp.fontSize = fs;
    sp.weight = 400;
    sp.baseColor = color;
    sp.highlightColor = subtleShimmerHighlight(color, ctrl->isDarkTheme());
    sp.ellipsis = true;
    el::ui::TextShimmer(sp, std::move(mod));
    return;
  }
  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
  sf.size = fs;
  sf.weight = 400;
  sf.lineHeight = lh;
  el::ui::TextProps tp{text, el::Tk::kFontBase, tok};
  tp.fontSpec = &sf;
  tp.maxLines = 1;
  tp.ellipsis = true;
  el::ui::Text(tp, std::move(mod));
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
                              float max_w,
                              bool running,
                              el::Color highlight_col) {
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
    if (running) {
      el::ui::TextShimmerProps sp;
      sp.text = text;
      sp.active = true;
      sp.fontSize = font_size;
      sp.weight = 400;
      sp.baseColor = line_col;
      sp.highlightColor = highlight_col;
      sp.ellipsis = true;
      el::ui::TextShimmer(sp);
      return;
    }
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

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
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
      const bool settled_cue = sc.is_error || sc_interrupted;
      const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;
      const el::TokenId title_tok = hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
      const el::TokenId summary_tok =
          sc.is_error ? el::Tk::kColorDanger : (sc_interrupted ? warnLabelToken() : title_tok);
      const el::Color summary_col = sc.is_error ? pal.danger : (sc_interrupted ? pal.warning : fg);
      const std::wstring sc_title(localizeSubCallTitle(sc.name, ctrl->isEnglish()));
      const int title_weight = sc.name.starts_with(L"cordis_") ? 500 : 400;

      const bool is_file_subcall =
          !sc.file_path.empty() &&
          (sc.variant == ToolVariant::Read || sc.variant == ToolVariant::Write ||
           sc.variant == ToolVariant::Edit || sc.variant == ToolVariant::Image);
      const bool has_patch_files = !sc.patch_files.empty();
      const bool patch_is_links =
          has_patch_files && (sc.patch_files.size() > 1 || !sc.patch_files.front().moved_from.empty());
      const bool single_patch_file =
          has_patch_files && !patch_is_links && !sc.file_path.empty();
      const bool single_file = is_file_subcall || single_patch_file;
      const bool can_link_single = single_file && !settled_cue && sc.file_link;
      const bool can_link_targets = patch_is_links && !settled_cue && !sc_running && sc.file_link;

      const std::wstring plain_text = sc.is_error ? firstErrorLine(sc)
                                                  : (sc_interrupted
                                                         ? (sc.summary.empty() ? sc.file_path : sc.summary)
                                                         : (sc.summary.empty() ? sc.file_path : sc.summary));
      const bool has_summary_slot =
          can_link_single || (patch_is_links) || !plain_text.empty();

      // 原版可展开条件：file mutation/search/web/read 子调用只有 OUT 文本，read_image 提供图片卡，bash 提供终端卡
      const bool has_image_card =
          sc.variant == ToolVariant::Image && !sc.is_error && sc.tool_image.isValid();
      bool expandable = false;
      if (sc.variant == ToolVariant::Bash) {
        expandable = !sc.args_utf8.empty() || !sc.output_utf8.empty();
      } else if (has_image_card) {
        expandable = true;
      } else if (isOutputOnlyVariant(sc.variant)) {
        expandable = !sc.running && !sc.output_utf8.empty();
      } else {
        expandable = !sc.args_utf8.empty() || !sc.output_utf8.empty() || sc.hasToolMeta();
      }
      const bool body_open = expandable && open;

      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(24.f + delta)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .clipContent()
                .cursorShape(expandable ? el::CursorShape::Hand : el::CursorShape::Arrow),
            makeHoverClickHandler(sc_hover, expandable, [sc_open]() mutable { sc_open.set(!sc_open.peek()); }),
            [&]() {
              const float ic_sz = 14.f + delta;
              renderCrossFadeSlotChevron(
                  expandable && (hot || body_open), body_open, ic_sz,
                  [v = sc.variant, ic_sz, fg]() { renderToolVariantIcon(v, ic_sz, fg); },
                  fg, false);

              const float sc_lh = 24.f + delta;
              el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
              nf.size = secondary_fs;
              nf.weight = title_weight;
              nf.lineHeight = sc_lh;
              const float sc_name_w = std::ceil(el::measureText(sc_title, nf, 1000.f, false).w) + 1.f;
              el::ui::TextProps np{sc_title, el::Tk::kFontBase, title_tok};
              np.fontSpec = &nf;
              np.wrap = false;
              el::ui::Text(np, el::Mod().fixedWidth(sc_name_w));

              if (has_summary_slot) renderToolSepDot(pal);

              el::ui::Row(
                  el::Mod().growWeight(1.f).fixedHeight(sc_lh).gapSize(4.f).alignItems(el::Align::Center).clipContent(),
                  [&]() {
                    const float link_max_w = std::max(120.f, resolveChatContentWidth(ctrl) - 160.f);
                    if (sc.is_error || sc_interrupted) {
                      renderSummaryText(ctrl, plain_text, secondary_fs, sc_lh, summary_tok, summary_col,
                                        sc_running, el::Mod().growWeight(1.f));
                    } else if (can_link_single) {
                      const std::wstring& fp = single_patch_file ? sc.patch_files.front().path : sc.file_path;
                      renderPathContextMenu(
                          0x7073637478ULL ^ (item.stable_id * 31ULL + i),
                          ctrl, fp, false, [&]() {
                            renderToolDottedLinkText(
                                fp, secondary_fs, sc_lh, title_tok, fg,
                                [ctrl, p = fp]() { ctrl->openWorkspaceFileInDock(p); },
                                link_max_w, sc_running,
                                subtleShimmerHighlight(fg, ctrl->isDarkTheme()));
                          });
                    } else if (patch_is_links && can_link_targets) {
                      el::ui::Row(el::Mod().alignItems(el::Align::Center).clipContent(), [&]() {
                        for (size_t ti = 0; ti < sc.patch_files.size(); ++ti) {
                          const auto& pf = sc.patch_files[ti];
                          if (ti > 0) {
                            el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                            cf.size = secondary_fs;
                            cf.lineHeight = sc_lh;
                            el::ui::TextProps cp{L", ", el::Tk::kFontBase, title_tok};
                            cp.fontSpec = &cf;
                            cp.wrap = false;
                            el::ui::Text(cp);
                          }
                          if (!pf.moved_from.empty()) {
                            const std::wstring mv = pf.moved_from + L" → ";
                            renderSummaryText(ctrl, mv, secondary_fs, sc_lh, title_tok, fg, false, el::Mod());
                          }
                          if (pf.op == 'D') {
                            renderSummaryText(ctrl, pf.path, secondary_fs, sc_lh, title_tok, fg, false, el::Mod());
                          } else {
                            renderPathContextMenu(
                                0x7074666C69ULL ^ (item.stable_id * 31ULL + i * 13ULL + ti),
                                ctrl, pf.path, false, [&]() {
                                  renderToolDottedLinkText(
                                      pf.path, secondary_fs, sc_lh, title_tok, fg,
                                      [ctrl, p = pf.path]() { ctrl->openWorkspaceFileInDock(p); });
                                });
                          }
                        }
                      });
                    } else {
                      renderSummaryText(ctrl, plain_text, secondary_fs, sc_lh, summary_tok, summary_col,
                                        sc_running, el::Mod().growWeight(1.f));
                    }

                    if (!settled_cue && !sc.summary_suffix.empty()) {
                      el::FontSpec sff = el::Tok::font(el::Tk::kFontBase);
                      sff.size = secondary_fs;
                      sff.weight = 400;
                      sff.lineHeight = sc_lh;
                      const float sw = std::ceil(el::measureText(sc.summary_suffix, sff, 1000.f, false).w) + 2.f;
                      if (sc_running) {
                        el::ui::TextShimmerProps sh;
                        sh.text = sc.summary_suffix;
                        sh.active = true;
                        sh.fontSize = secondary_fs;
                        sh.weight = 400;
                        sh.baseColor = fg;
                        sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
                        el::ui::TextShimmer(sh, el::Mod().fixedWidth(sw));
                      } else {
                        el::ui::TextProps sft{sc.summary_suffix, el::Tk::kFontBase, title_tok};
                        sft.fontSpec = &sff;
                        sft.wrap = false;
                        el::ui::Text(sft, el::Mod().fixedWidth(sw));
                      }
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
                  });
            });

        if (expandable) {
          renderAnimatedDisclosure(body_open, [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().padding(4.f, 4.f, 0.f, 4.f).gapSize(6.f), [&]() {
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
              synth.tool_image = sc.tool_image;
              synth.tool_card_type = sc.card_type;
              synth.is_error = sc.is_error;
              synth.interrupted = sc_interrupted;
              synth.tool_done = !sc.running || sc_interrupted;

              if (sc.variant == ToolVariant::Bash) {
                el::ui::Key(0x50534342415348ULL, [&]() { renderBashToolBlock(ctrl, synth, aw, ow, pal); });
              } else if (has_image_card) {
                el::ui::Key(0x505343494D4700ULL, [&]() {
                  auto img_preview_urls = el::ui::UseState<std::vector<std::wstring>>({});
                  const std::wstring img_path = ctrl->resolveAttachmentImagePath(sc.tool_image.attachment_id);
                  if (img_path.empty()) return;
                  std::vector<std::wstring> urls = {img_path};
                  if (img_preview_urls.peek() != urls) img_preview_urls.mutate() = urls;
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                    el::ui::ImageProps ip;
                    ip.src = img_path;
                    ip.fit = el::ui::ImageFit::Contain;
                    ip.previewList = &img_preview_urls.peek();
                    ip.initialIndex = 0;
                    ip.hideOnClickModal = true;
                    el::ui::Image(ip, el::Mod().maxSize(480.f, 280.f).radius(12.f).border(pal.border_l1, 1.f)
                                          .cursorShape(el::CursorShape::Hand));
                    el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
                    mf.size = 11.f;
                    el::ui::TextProps path_props{utf::utf8ToWide(sc.tool_image.path), el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    path_props.fontSpec = &mf;
                    path_props.wrap = true;
                    el::ui::Text(path_props);
                    std::wstring size_line = std::to_wstring(sc.tool_image.width) + L"x" +
                                              std::to_wstring(sc.tool_image.height) + L"px，" +
                                              std::to_wstring(sc.tool_image.bytes) + L" 字节";
                    if (sc.tool_image.original_width > 0 && sc.tool_image.original_height > 0) {
                      size_line = std::to_wstring(sc.tool_image.width) + L"x" +
                                  std::to_wstring(sc.tool_image.height) + L"px（由 " +
                                  std::to_wstring(sc.tool_image.original_width) + L"x" +
                                  std::to_wstring(sc.tool_image.original_height) + L"px 缩小），" +
                                  std::to_wstring(sc.tool_image.bytes) + L" 字节";
                    }
                    el::ui::TextProps size_props{size_line, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    size_props.fontSpec = &mf;
                    el::ui::Text(size_props);
                    if (!sc.tool_image.extra_text.empty()) {
                      el::ui::TextProps extra_props{sc.tool_image.extra_text, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                      extra_props.wrap = true;
                      el::ui::Text(extra_props);
                    }
                  });
                });
              } else if (isOutputOnlyVariant(sc.variant)) {
                el::ui::Key(0x5053434F555400ULL, [&]() {
                  renderIoCardBlock(ctrl, {}, ow, sc.is_error, !sc.running && !sc_interrupted, pal);
                });
              } else {
                bool rendered_meta = false;
                if (synth.hasToolMeta()) {
                  el::ui::Key(0x5053434D455441ULL, [&]() {
                    rendered_meta = ctrl->uiPluginHost().renderToolMetaCard(synth, pal);
                  });
                }
                if (!rendered_meta) {
                  el::ui::Key(0x505343494F4344ULL, [&]() {
                    renderIoCardBlock(ctrl, aw, ow, sc.is_error, !sc.running && !sc_interrupted, pal);
                  });
                }
              }

              if (ctrl->config().show_code_work_view && !sc.call_id.empty()) {
                el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::End), [&]() {
                  renderInspectPill(ctrl, pal, [ctrl, cid = sc.call_id, seq = item.seq]() {
                    ctrl->inspectToolCallInTrajectory(cid, seq);
                  });
                });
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
