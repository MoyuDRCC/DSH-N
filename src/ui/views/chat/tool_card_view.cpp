#include "ui/views/chat/chat_views.h"
#include "ui/views/chat/cua_action_row.h"

#include "base/utf.h"
#include "ui/model/process_grouper.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/tool_card_blocks.h"
#include "ui/views/chat/workflow_run_view.h"
#include "ui/views/inspect/timeline_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <filesystem>
#include <string>

namespace dsh::ui {

namespace {

void renderSepDot(const DshPalette& pal) {
  // 对齐原版 DisclosureRow：2×2 分隔点，固定 6px 宽（配合父 Row 6px gap 形成精确 8px 左右留白，且超长摘要时不收缩）
  el::ui::Box(el::Mod().fixedWidth(6.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center), [&]() {
    el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
  });
}

// 对齐原版 ToolRow .fileLink / .fileTargetLink：纯文本继承行色 + 1px 点状下划线（无彩色图标与背景胶囊）
struct DottedLinkVisual : el::VisualBase {
  el::Color line_color;
  float font_size = 13.f;
};

void drawDottedUnderline(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DottedLinkVisual*>(vp);
  if (v.bounds.w <= 2.f) return;
  // 基线下方 3px（相对行中心居中文字），1px 圆点 + 2px 间距
  const float y = std::floor(v.bounds.y + (v.bounds.h + v.font_size) * 0.5f + 1.5f);
  const float x_end = v.bounds.right();
  for (float x = v.bounds.x; x < x_end; x += 3.f) {
    cv.fillRect(el::Rect{x, y, 1.f, 1.f}, v.line_color);
  }
}

void renderDottedLinkText(std::wstring_view text,
                          float font_size,
                          float line_h,
                          el::TokenId color_tok,
                          el::Color line_col,
                          std::function<void()> on_click,
                          float max_w = 0.f) {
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
  el::Modifier mod = el::Mod().fixedHeight(line_h).alignItems(el::Align::Center).clipContent().cursorShape(el::CursorShape::Hand);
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

void renderToolVariantIcon(ToolVariant variant, float size, el::Color color) {
  // 对齐原版 GenericToolCard VARIANT_ICONS：Read 用 BrowseDoc、Code 用 CodeHash、Write/Edit 用 EditPen、Todo 用 Checklist、Generic 用 Sparkle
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

const wchar_t* detectRunCodeLanguage(std::wstring_view code) noexcept {
  if (code.find(L"def ") != std::wstring_view::npos || code.find(L"import ") != std::wstring_view::npos ||
      code.find(L"except ") != std::wstring_view::npos) {
    if (code.find(L"const ") == std::wstring_view::npos && code.find(L"await ") == std::wstring_view::npos) {
      return L"python";
    }
  }
  return L"typescript";
}

// 渲染 PTC 子调用列表（对齐原版 SubCallList：>24 条初显 20 条 + 点击翻倍省略行，展开复用统一 IN/OUT 卡）
void renderPtcSubCallsList(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal,
                           float body_fs,
                           float secondary_fs) {
  if (item.sub_calls.empty()) return;
  constexpr size_t kSubCallListLimit = 24;
  constexpr size_t kSubCallListInitial = 20;
  const float delta = body_fs - 14.f;
  auto limit_st = el::ui::UseState<size_t>(kSubCallListInitial);
  const size_t total = item.sub_calls.size();
  const size_t shown = (total > kSubCallListLimit) ? std::min(total, limit_st.get()) : total;
  const size_t omitted = total - shown;

  for (size_t i = 0; i < shown; ++i) {
    const auto& sc = item.sub_calls[i];
    el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
      auto sc_hover = el::ui::UseState(false);
      auto sc_open = el::ui::UseState(false);
      const bool hot = sc_hover.get();
      const bool open = sc_open.get();
      const bool sc_running = sc.running && ctrl->isAgentRunning();
      const bool has_io = !sc.args_utf8.empty() || !sc.output_utf8.empty() || sc.hasToolMeta();
      const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;
      const el::TokenId title_tok = hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
      const el::TokenId summary_tok = sc.is_error ? el::Tk::kColorDanger : title_tok;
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

                if (is_file_subcall) {
                  renderSepDot(pal);
                  const el::TokenId link_tok = sc.is_error ? el::Tk::kColorDanger : title_tok;
                  const el::Color link_col = sc.is_error ? pal.danger : fg;
                  const float link_max_w = std::max(120.f, resolveChatContentWidth(ctrl) - 160.f);
                  renderPathContextMenu(
                      0x7073637478ULL ^ (item.stable_id * 31ULL + i),
                      ctrl, sc.file_path, false, [&]() {
                        renderDottedLinkText(sc.file_path, secondary_fs, sc_lh, link_tok, link_col,
                                             [ctrl, fp = sc.file_path]() { ctrl->openWorkspaceFileInDock(fp); }, link_max_w);
                      });
                } else if (!sc.summary.empty()) {
                  renderSepDot(pal);
                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = secondary_fs;
                  sf.lineHeight = sc_lh;
                  el::ui::TextProps sp{sc.summary, el::Tk::kFontBase, summary_tok};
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
              // 已知子调用变体复用富结构渲染器（Bash / Read / Search / Web），其余回退统一 IO 卡
              ChatDisplayItem synth;
              synth.stable_id = (item.stable_id * 131ULL) ^ static_cast<uint64_t>(i + 1);
              synth.tool_name = sc.name;
              synth.tool_variant = sc.variant;
              synth.tool_file_path = sc.file_path;
              synth.tool_args_utf8 = sc.args_utf8;
              synth.tool_output_utf8 = sc.output_utf8;
              synth.tool_meta_json = sc.tool_meta_json;
              synth.is_error = sc.is_error;
              synth.tool_done = !sc.running;
              if (synth.hasToolMeta() && ctrl->uiPluginHost().renderToolMetaCard(synth, pal)) {
              } else if (sc.variant == ToolVariant::Bash) {
                renderBashToolBlock(ctrl, synth, aw, ow, pal);
              } else if (!sc.is_error && sc.variant == ToolVariant::Read && !ow.empty()) {
                renderReadToolBlock(ctrl, synth, ow, pal);
              } else if (sc.variant == ToolVariant::Search && renderSearchToolBlock(ctrl, synth, ow, pal)) {
              } else if (sc.variant == ToolVariant::Web && renderWebToolBlock(ctrl, synth, aw, ow, pal, body_fs)) {
              } else {
                renderIoCardBlock(ctrl, aw, ow, sc.is_error, !sc.running, pal);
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
}

// 返回 true 表示卡片内部已承接右上角 Inspect 胶囊（ToolDetails 键值卡），外层不再重复占位
bool renderExpandedToolBody(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            float body_fs,
                            bool scope_hovered,
                            std::function<void()> on_inspect) {
  // 仅在展开态按需转换并缓存大文本载荷，闭合态零额外宽字符串分配；Diff 展开态 Hook 置于顶层确保槽位稳定
  struct ExpandedPayloadCache {
    uint64_t rev = 0;
    std::wstring args_w;
    std::wstring out_w;
    std::wstring before_w;
    std::wstring after_w;
  };
  auto cache_state = el::ui::UseState(std::make_shared<ExpandedPayloadCache>());
  auto full_diff = el::ui::UseState(false);
  auto img_preview_urls = el::ui::UseState(std::vector<std::wstring>{});
  auto cache = cache_state.peek();
  if (cache->rev != item.revision) {
    cache->rev = item.revision;
    cache->args_w = utf::utf8ToWide(item.tool_args_utf8);
    cache->out_w = utf::utf8ToWide(item.tool_output_utf8);
    cache->before_w = utf::utf8ToWide(item.diff_before_utf8);
    cache->after_w = utf::utf8ToWide(item.diff_after_utf8);
  }

  bool inline_inspect = false;
  el::ui::Column(el::Mod().fillMaxWidth().padding(4.f, 4.f, 0.f, 4.f).gapSize(8.f), [&]() {
    if (item.tool_card_type == "plan_review" && item.hasToolMeta()) {
      const nlohmann::json meta = item.parseToolMeta();
      renderPlanApprovalCard(ctrl, meta, pal, body_fs);
      return;
    }

    if (item.tool_variant == ToolVariant::Question && !item.questions.empty()) {
      renderAskQuestionHistoryCard(ctrl, item, pal);
      return;
    }

    // apply_patch 多文件跳转芯片条
    if (!item.patch_files.empty() && item.patch_files.size() > 1) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
        for (size_t i = 0; i < std::min<size_t>(item.patch_files.size(), 6); ++i) {
          const auto& pf = item.patch_files[i];
          el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                pal.bg_subtle, pal.bg_hover, 6.f, pal.border_l1, 1.f,
                el::ui::makeClickHandler([ctrl, p = pf.path, ln = pf.first_line]() {
                  ctrl->openWorkspaceFileInDock(p, ln);
                }),
                [&]() {
                  renderFileTypeBadge(pf.path, 13.f);
                  el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
                  ff.size = 11.5f;
                  el::ui::TextProps fp{pf.path, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  fp.fontSpec = &ff;
                  el::ui::Text(fp);
                  renderDiffStatBadges(pf.added, pf.removed, 10.5f, true);
                });
          });
        }
      });
    }

    // PTC 程序源代码与统一 OUT 卡片（对齐原版 ToolRow variant=code）
    if (item.isPtcCard()) {
      if (!cache->args_w.empty()) {
        const float code_fs = static_cast<float>(ctrl->codeFontSizePx());
        const wchar_t* lang = detectRunCodeLanguage(cache->args_w);
        el::ui::CodeBlockProps cb;
        cb.code = cache->args_w;
        cb.language = lang;
        cb.fontSize = code_fs;
        cb.lineHeight = code_fs + 8.f;
        cb.showHeader = true;
        cb.title = lang;
        cb.maxHeight = 260.f;
        el::ui::CodeBlock(cb, el::Mod().fillMaxWidth());
      }
      if (!cache->out_w.empty()) {
        renderIoCardBlock(ctrl, {}, cache->out_w, item.is_error, false, pal);
      }
      return;
    }

    // 待办清单更新卡片（委托结构化 Todo Diff 块）
    if (item.tool_variant == ToolVariant::Todo && !item.tool_todos.empty()) {
      renderTodoDiffBlock(ctrl, item, pal);
      return;
    }

    // WebSearch / WebFetch 结构化结果卡
    if (renderWebToolBlock(ctrl, item, cache->args_w, cache->out_w, pal, body_fs)) {
      return;
    }

    // Search (grep / glob) 结构化分组结果卡
    if (renderSearchToolBlock(ctrl, item, cache->out_w, pal)) {
      return;
    }

    // 图片读取内联预览（使用 previewList 灯箱模态，出错时不回退读取本地旧文件，并附带 imageMeta 说明行）
    if (item.tool_variant == ToolVariant::Image) {
      std::wstring img_path = ctrl->resolveAttachmentImagePath(item.image_attachment_id);
      if (img_path.empty() && !item.is_error && !item.tool_file_path.empty() && !ctrl->isActiveWorkspaceRemote()) {
        std::filesystem::path wp(ctrl->activeWorkspacePath());
        std::filesystem::path cand = wp / std::filesystem::path(item.tool_file_path);
        std::error_code ec;
        if (std::filesystem::exists(cand, ec)) img_path = cand.wstring();
      }
      if (!img_path.empty()) {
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
          std::wstring meta_caption = item.tool_file_path;
          if (item.hasToolMeta()) {
            const nlohmann::json mj = item.parseToolMeta();
            const int w = mj.value("width", 0);
            const int h = mj.value("height", 0);
            if (w > 0 && h > 0) {
              if (!meta_caption.empty()) meta_caption += L" · ";
              meta_caption += std::to_wstring(w) + L"×" + std::to_wstring(h);
            }
          }
          if (!meta_caption.empty()) {
            el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
            mf.size = 11.f;
            el::ui::TextProps mp{meta_caption, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
            mp.fontSpec = &mf;
            mp.maxLines = 1;
            mp.ellipsis = true;
            el::ui::Text(mp);
          }
        });
        return;
      }
    }

    // 代码编辑 / 写入 / 补丁：按实际改动行数自适应高度（默认上限 16 行，超出提供一键展开）
    if (!cache->before_w.empty() || !cache->after_w.empty()) {
      const size_t approx_lines =
          std::max<size_t>(4, static_cast<size_t>(item.diff_added + item.diff_removed) + 6u);
      const bool needs_expand = (approx_lines > 16u);
      const float diff_h = full_diff.get()
                               ? std::clamp(static_cast<float>(approx_lines) * 20.f + 56.f, 200.f, 640.f)
                               : std::clamp(static_cast<float>(std::min<size_t>(approx_lines, 16u)) * 20.f + 52.f, 120.f, 360.f);
      el::ui::CodeDiffProps diff;
      diff.leftText = cache->before_w;
      diff.rightText = cache->after_w;
      diff.leftTitle = ctrl->isEnglish() ? L"Original" : L"原内容";
      diff.rightTitle = item.tool_file_path.empty()
                            ? (ctrl->isEnglish() ? L"Updated" : L"修改后")
                            : item.tool_file_path.c_str();
      diff.language = item.diff_lang.empty() ? L"text" : item.diff_lang.c_str();
      diff.fontSize = static_cast<float>(ctrl->codeFontSizePx());
      diff.sideBySide = false;
      diff.collapseUnchanged = true;
      diff.contextLines = 3;
      diff.showHeader = true;
      diff.framed = true;
      el::ui::CodeDiffView(diff, el::Mod().fillMaxWidth().fixedHeight(diff_h));
      if (needs_expand) {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fillMaxWidth().fixedHeight(24.f).justifyContent(el::Justify::Center).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
            el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
            el::ui::makeClickHandler([full_diff]() mutable { full_diff.set(!full_diff.peek()); }),
            [&]() {
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 11.5f;
              el::ui::TextProps tp{
                  full_diff.get() ? ctrl->tr(L"收起 Diff 视图", L"Collapse diff")
                                  : ctrl->tr(L"展开更多 Diff 行", L"Expand full diff"),
                  el::Tk::kFontBase, el::Tk::kColorPrimary};
              tp.fontSpec = &tf;
              el::ui::Text(tp);
            });
      }
      // 对齐原版 ToolRow.tsx:354-361：Diff 失败时复用统一 .ioCard 展示红字 OUT，不再使用红底警告框
      if (item.is_error && !cache->out_w.empty()) {
        renderIoCardBlock(ctrl, {}, cache->out_w, true, true, pal);
      }
      return;
    }

    // 命令行终端执行卡片（ANSI 着色 + 隐藏 exit 0 + 复制输出反馈）
    if (item.tool_variant == ToolVariant::Bash) {
      renderBashToolBlock(ctrl, item, cache->args_w, cache->out_w, pal);
      return;
    }

    // 插件扩展工具卡片优先托管（截屏类工具同步附加灯箱预览）
    if (ctrl->uiPluginHost().renderToolMetaCard(item, pal)) {
      if (!item.image_attachment_id.empty()) {
        const std::wstring img_path = ctrl->resolveAttachmentImagePath(item.image_attachment_id);
        if (!img_path.empty()) {
          std::vector<std::wstring> urls = {img_path};
          if (img_preview_urls.peek() != urls) img_preview_urls.mutate() = urls;
          el::ui::ImageProps ip;
          ip.src = img_path;
          ip.fit = el::ui::ImageFit::Contain;
          ip.previewList = &img_preview_urls.peek();
          ip.initialIndex = 0;
          ip.hideOnClickModal = true;
          el::ui::Image(ip, el::Mod().maxSize(480.f, 280.f).radius(12.f).border(pal.border_l1, 1.f)
                                .cursorShape(el::CursorShape::Hand));
        }
      }
      return;
    }

    // 文件读取代码块（委托结构化 ReadBlock：剥离嵌入式行号、支持折行切换与 8+8 折叠）
    if (!item.is_error && item.tool_variant == ToolVariant::Read && !cache->out_w.empty()) {
      renderReadToolBlock(ctrl, item, cache->out_w, pal);
      return;
    }

    // 通用 / MCP / 子代理统一 IN / OUT 分栏卡片（KV 详情卡内置右上角 Inspect）
    if (!cache->args_w.empty() || !cache->out_w.empty() || item.tool_done) {
      inline_inspect = renderSplitIoToolBlock(ctrl, item, cache->args_w, cache->out_w, pal,
                                              scope_hovered, std::move(on_inspect));
    }
  });
  return inline_inspect;
}

void renderSingleToolRow(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const DshPalette& pal,
                         float body_fs,
                         float secondary_fs,
                         bool as_program_source,
                         bool is_open,
                         std::function<void()> on_toggle) {
  const float delta = body_fs - 14.f;
  const float row_lh = 24.f + delta;
  auto scope_hover = el::ui::UseState(false);
  auto row_hover = el::ui::UseState(false);
  const bool hot = row_hover.get();
  const bool running = !item.tool_done && !item.interrupted && ctrl->isAgentRunning();
  const bool has_nonzero_exit = (item.has_exit_code && item.exit_code != 0);
  const bool settled_with_cue = (item.is_error || item.interrupted);
  const bool has_inspect = ctrl->config().show_code_work_view && !item.call_id.empty();
  const bool preparing = (!item.tool_done && !item.interrupted && item.tool_args_utf8.empty() &&
                          item.tool_output_utf8.empty() && item.tool_summary.empty() &&
                          item.tool_file_path.empty() && item.sub_calls.empty());
  const bool has_body = as_program_source
                            ? (!item.tool_args_utf8.empty() || !item.tool_output_utf8.empty())
                            : (!item.tool_args_utf8.empty() || !item.tool_output_utf8.empty() ||
                               !item.diff_before_utf8.empty() || !item.diff_after_utf8.empty() ||
                               !item.patch_files.empty() || !item.tool_todos.empty() ||
                               !item.questions.empty() || item.tool_variant == ToolVariant::Image ||
                               item.tool_variant == ToolVariant::Bash ||
                               item.hasToolMeta() || item.tool_done);
  const bool expandable = !preparing && (has_body || has_inspect);

  const bool is_timeline_tasks =
      (!as_program_source && (item.tool_name == L"timeline_tasks" || item.tool_card_type == "timeline"));
  struct TlSummaryCache {
    uint64_t rev = 0;
    int decimals = -1;
    TimelineTaskReceiptSummary rc;
  };
  auto tl_cache_st = el::ui::UseState(std::make_shared<TlSummaryCache>());
  TimelineTaskReceiptSummary tl_rc;
  if (is_timeline_tasks && !running && !item.is_error && item.hasToolMeta()) {
    int dec = 2;
    if (auto* pm = ctrl->hostPluginManager()) {
      if (auto tl_svc = pm->services().get<plugin::TimelineService>()) {
        dec = tl_svc->snapshot()->progress_decimals;
      }
    }
    auto c = tl_cache_st.peek();
    if (c->rev != item.revision || c->decimals != dec) {
      c->rev = item.revision;
      c->decimals = dec;
      c->rc = extractTimelineTaskReceiptSummary(item, dec);
    }
    tl_rc = c->rc;
  }

  // 对齐原版 ToolRow：仅无退出码的错误摘要标红，中断态以暖琥珀展示于摘要位，图标与标题保持三阶/二阶灰
  const el::Color fg = (hot && expandable) ? pal.text_secondary : pal.text_tertiary;
  const el::TokenId title_tok = (hot && expandable) ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
  const el::TokenId summary_tok =
      (item.is_error && !has_nonzero_exit)
          ? el::Tk::kColorDanger
          : (item.interrupted && !has_nonzero_exit ? warnLabelToken() : title_tok);
  const int title_weight = item.tool_name.starts_with(L"cordis_") ? 500 : 400;
  const std::wstring_view row_title = as_program_source
      ? ctrl->tr(L"源代码", L"Source code")
      : (is_timeline_tasks
             ? (running ? ctrl->tr(L"正在保存任务进展…", L"Saving task progress…")
                        : (item.is_error ? ctrl->tr(L"任务更新未确认", L"Task update not confirmed")
                                         : ctrl->tr(L"更新任务进展", L"Update task progress")))
             : std::wstring_view(item.title));
  const ToolVariant row_variant = as_program_source ? ToolVariant::Code : item.tool_variant;

  // 外层 Column 充当原版 [data-inspect-scope]，悬停整块时显现 Inspect 药丸
  el::ui::Column(
      el::Mod().fillMaxWidth(),
      [scope_hover](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) scope_hover.set(true);
        else if (ev.type == el::EventType::PointerLeave) scope_hover.set(false);
        return false;
      },
      [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(row_lh)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .cursorShape(expandable ? el::CursorShape::Hand : el::CursorShape::Arrow),
            makeHoverClickHandler(row_hover, expandable, std::move(on_toggle)),
            [&]() {
              // 对齐原版 DisclosureRow：仅可展开行允许 100ms 业务图标 ↔ 折叠箭头交叉淡换
              const float ic_sz = 14.f + delta;
              renderCrossFadeSlotChevron(
                  expandable && (hot || is_open), is_open, ic_sz,
                  [is_timeline_tasks, v = row_variant, ic_sz, fg]() {
                    if (is_timeline_tasks) renderDshIcon(DshIcon::Timeline, ic_sz, fg);
                    else renderToolVariantIcon(v, ic_sz, fg);
                  },
                  fg, false);

              if (running) {
                std::wstring live_row(row_title);
                if (!as_program_source && !is_timeline_tasks) {
                  if (!item.tool_file_path.empty()) {
                    live_row += L" · " + (!item.tool_summary.empty() ? item.tool_summary : item.tool_file_path);
                  } else if (!item.tool_summary.empty()) {
                    live_row += L" · " + item.tool_summary;
                  }
                }
                el::ui::TextShimmerProps sh;
                sh.text = live_row;
                sh.active = true;
                sh.fontSize = secondary_fs;
                sh.weight = title_weight;
                sh.baseColor = fg;
                sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
                el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
              } else {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = secondary_fs;
                tf.weight = title_weight;
                tf.lineHeight = row_lh;
                const float title_w = std::ceil(el::measureText(std::wstring(row_title), tf, 1000.f, false).w) + 1.f;
                el::ui::TextProps tp{row_title, el::Tk::kFontBase, title_tok};
                tp.fontSpec = &tf;
                tp.wrap = false;
                el::ui::Text(tp, el::Mod().fixedWidth(title_w));

                if (is_timeline_tasks && tl_rc.valid) {
                  renderTimelineTaskRowHeaderInline(*ctrl, tl_rc, is_open, secondary_fs, row_lh, title_tok, pal);
                } else if (!as_program_source) {
                  const bool has_error_summary = (item.is_error && !has_nonzero_exit && !item.tool_error_summary.empty());
                  const bool has_summary_area =
                      (item.interrupted && !has_nonzero_exit) ||
                      has_error_summary ||
                      (!item.patch_files.empty() && !settled_with_cue) ||
                      (!item.tool_file_path.empty() && !settled_with_cue) ||
                      !item.tool_summary.empty() || !item.tool_file_path.empty();

                  if (has_summary_area) renderSepDot(pal);

                  // 独立弹性内容槽：仅摘要/路径可收缩省略，固定宽度的 Suffix / Diff 统计与 ExitCode 紧随其后且永不被挤压
                  el::ui::Row(
                      el::Mod().growWeight(1.f).fixedHeight(row_lh).gapSize(6.f).alignItems(el::Align::Center).clipContent(),
                      [&]() {
                        if (item.interrupted && !has_nonzero_exit) {
                          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                          sf.size = secondary_fs;
                          sf.weight = 400;
                          sf.lineHeight = row_lh;
                          el::ui::TextProps sp{ctrl->tr(L"已停止", L"Stopped"), el::Tk::kFontBase, warnLabelToken()};
                          sp.fontSpec = &sf;
                          sp.maxLines = 1;
                          sp.ellipsis = true;
                          el::ui::Text(sp);
                        } else if (has_error_summary) {
                          std::wstring err_sum = item.tool_error_summary;
                          if (err_sum.find(L"AutoReviewDeniedError") != std::wstring::npos) {
                            err_sum = std::wstring(ctrl->tr(L"自动审核已拦截", L"Denied by auto-review"));
                          }
                          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                          sf.size = secondary_fs;
                          sf.weight = 400;
                          sf.lineHeight = row_lh;
                          el::ui::TextProps sp{err_sum, el::Tk::kFontBase, el::Tk::kColorDanger};
                          sp.fontSpec = &sf;
                          sp.maxLines = 1;
                          sp.ellipsis = true;
                          el::ui::Text(sp, el::Mod().growWeight(1.f));
                        } else if (!item.patch_files.empty() && !settled_with_cue) {
                          el::ui::Row(el::Mod().alignItems(el::Align::Center).clipContent(), [&]() {
                            const size_t inline_cap = std::min<size_t>(item.patch_files.size(), 3);
                            for (size_t pi = 0; pi < inline_cap; ++pi) {
                              if (pi > 0) {
                                el::FontSpec cmf = el::Tok::font(el::Tk::kFontBase);
                                cmf.size = secondary_fs;
                                cmf.lineHeight = row_lh;
                                el::ui::TextProps cmp{L", ", el::Tk::kFontBase, title_tok};
                                cmp.fontSpec = &cmf;
                                cmp.wrap = false;
                                el::ui::Text(cmp);
                              }
                              const auto& pf = item.patch_files[pi];
                              const std::wstring base = std::filesystem::path(pf.path).filename().wstring();
                              renderPathContextMenu(
                                  0x7066637478ULL ^ (item.stable_id * 31ULL + pi),
                                  ctrl, pf.path, false, [&]() {
                                    renderDottedLinkText(base.empty() ? pf.path : base, secondary_fs, row_lh, title_tok, fg,
                                                         [ctrl, fp = pf.path]() { ctrl->openWorkspaceFileInDock(fp); }, 160.f);
                                  });
                            }
                            if (item.patch_files.size() > inline_cap) {
                              el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                              mf.size = secondary_fs;
                              mf.lineHeight = row_lh;
                              const std::wstring more_s = L", +" + std::to_wstring(item.patch_files.size() - inline_cap);
                              el::ui::TextProps mp{more_s, el::Tk::kFontBase, title_tok};
                              mp.fontSpec = &mf;
                              mp.wrap = false;
                              el::ui::Text(mp);
                            }
                          });
                        } else if (!item.tool_file_path.empty() && !settled_with_cue) {
                          const std::wstring_view chip_txt =
                              !item.tool_summary.empty() ? std::wstring_view(item.tool_summary) : std::wstring_view(item.tool_file_path);
                          renderPathContextMenu(
                              0x7466637478ULL ^ item.stable_id,
                              ctrl, item.tool_file_path, false, [&]() {
                                renderDottedLinkText(
                                    chip_txt, secondary_fs, row_lh, title_tok, fg,
                                    [ctrl, fp = item.tool_file_path, ln = item.tool_line_start]() {
                                      ctrl->openWorkspaceFileInDock(fp, ln);
                                    });
                              });
                        } else if (!item.tool_summary.empty() || !item.tool_file_path.empty()) {
                          const std::wstring_view sum_txt =
                              !item.tool_summary.empty() ? std::wstring_view(item.tool_summary) : std::wstring_view(item.tool_file_path);
                          // 提取完整未截断 URL（投影期已固化到 tool_web_url，折叠态零 JSON 解析）
                          std::wstring full_web_url;
                          if (!settled_with_cue && item.tool_variant == ToolVariant::Web) {
                            full_web_url = item.tool_web_url;
                            if (full_web_url.empty() &&
                                (sum_txt.starts_with(L"http://") || sum_txt.starts_with(L"https://")) &&
                                !sum_txt.ends_with(L"…")) {
                              full_web_url.assign(sum_txt);
                            }
                          }
                          const bool clickable_web_url =
                              !full_web_url.empty() &&
                              (full_web_url.starts_with(L"http://") || full_web_url.starts_with(L"https://"));
                          if (clickable_web_url) {
                            renderUrlContextMenu(
                                0x7775637478ULL ^ item.stable_id,
                                ctrl, full_web_url, [&]() {
                                  renderDottedLinkText(sum_txt, secondary_fs, row_lh, title_tok, fg,
                                                       [ctrl, url = full_web_url]() { ctrl->openChatLink(url); });
                                });
                          } else {
                            el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                            sf.size = secondary_fs;
                            sf.weight = 400;
                            sf.lineHeight = row_lh;
                            el::ui::TextProps sp{sum_txt, el::Tk::kFontBase, summary_tok};
                            sp.fontSpec = &sf;
                            sp.maxLines = 1;
                            sp.ellipsis = true;
                            el::ui::Text(sp);
                          }
                        }

                        if (!item.is_error && !item.interrupted && !item.tool_summary_suffix.empty()) {
                          el::FontSpec sff = el::Tok::font(el::Tk::kFontMono);
                          sff.size = std::max(10.5f, secondary_fs - 1.5f);
                          sff.lineHeight = row_lh;
                          const float sw = std::ceil(el::measureText(item.tool_summary_suffix, sff, 1000.f, false).w) + 2.f;
                          el::ui::TextProps sfp{item.tool_summary_suffix, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                          sfp.fontSpec = &sff;
                          sfp.wrap = false;
                          el::ui::Text(sfp, el::Mod().fixedWidth(sw));
                        }

                        if (!item.is_error && !item.interrupted) {
                          renderDiffStatBadges(item.diff_added, item.diff_removed,
                                               std::max(9.f, secondary_fs - 2.f), hot || is_open,
                                               true, 400, 4.f);
                        }

                        if (item.run_in_background) {
                          renderStatusPillBadge(ctrl->tr(L"后台", L"BG"), pal.accent, pal);
                        }
                        if (has_nonzero_exit) {
                          renderExitCodeBadge(item.exit_code, pal, ctrl->isEnglish());
                        } else if (!item.exit_signal.empty()) {
                          renderStatusPillBadge(L"signal " + item.exit_signal, pal.danger, pal);
                        } else if (item.null_exit_code) {
                          renderStatusPillBadge(ctrl->tr(L"无退出码", L"no exit code"), pal.warning, pal);
                        }
                      });
                }
              }

              if (!as_program_source && !item.subagent_session_id.empty()) {
                renderSmallIconBtn(
                    20.f, [&]() { renderDshIcon(DshIcon::PanelRight, 12.f, pal.accent); },
                    [ctrl, sid = item.subagent_session_id, title = item.tool_summary]() {
                      ctrl->openSessionInDock(sid, title);
                    });
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedHeight(20.f).padding(6.f, 0.f).gapSize(3.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    pal.accent_soft, pal.bg_hover, 6.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([ctrl, sid = item.subagent_session_id]() { ctrl->selectSession(sid); }),
                    [&]() {
                      el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                      bf.size = 11.f;
                      bf.weight = 500;
                      el::ui::TextProps bp{ctrl->tr(L"打开子会话", L"Open subagent"), el::Tk::kFontBase, el::Tk::kColorPrimary};
                      bp.fontSpec = &bf;
                      el::ui::Text(bp);
                    });
              }
            });

        // 展开态工具详情 + 悬停右上角叠层 Inspect 药丸（零底部空白占位，对齐原版 .detailsInspect）
        renderAnimatedDisclosure(expandable && is_open, [&]() {
          el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
            std::function<void()> inspect_cb;
            if (has_inspect) {
              inspect_cb = [ctrl, cid = item.call_id, seq = item.seq]() {
                ctrl->inspectToolCallInTrajectory(cid, seq);
              };
            }
            const bool inline_inspect =
                renderExpandedToolBody(ctrl, item, pal, body_fs, scope_hover.get(), inspect_cb);
            if (has_inspect && !inline_inspect && scope_hover.get()) {
              el::EmitSpec overlay;
              overlay.kind = el::ComponentKind::Box;
              overlay.layout = el::LayoutKind::Row;
              overlay.hitTestable = false;
              el::Emit(overlay,
                       el::Mod().fillMaxWidth().padding(0.f, 12.f, 12.f, 0.f)
                           .justifyContent(el::Justify::End).alignItems(el::Align::Start),
                       [&]() { renderInspectPill(ctrl, pal, std::move(inspect_cb)); });
            }
          });
        });
      });
}

// 对齐原版 ProgramCallRow + ToolCallTree .nested：聚合展示 PTC 共享活动、×N 计数与描述，外层展开态由 AppController 持久化防滚动丢失
void renderProgramCallItem(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal,
                           float body_fs,
                           float secondary_fs) {
  const float delta = body_fs - 14.f;
  const float row_lh = 24.f + delta;
  auto prog_hover = el::ui::UseState(false);
  auto source_open = el::ui::UseState(false);
  const bool program_calls_open =
      ChatPresentationPolicy::forMode(ctrl->config().step_display_mode).program_calls_open;
  const bool running = !item.tool_done && !item.interrupted && ctrl->isAgentRunning();

  const std::wstring& description = !item.tool_description.empty() ? item.tool_description : item.tool_summary;

  const size_t sub_count = item.sub_calls.size();
  const auto shared_act = sharedSubCallActivity(item.sub_calls);
  const bool preparing = (!item.tool_done && !item.interrupted && item.tool_args_utf8.empty() &&
                          item.tool_output_utf8.empty() && description.empty() && sub_count == 0);
  const bool disclosed = !preparing;
  const bool expanded = disclosed && (program_calls_open || !item.collapsed);
  const bool collapsible = disclosed && !program_calls_open;
  const bool hot = prog_hover.get();
  const el::Color fg = (hot && collapsible) ? pal.text_secondary : pal.text_tertiary;
  const el::TokenId title_tok = (hot && collapsible) ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;

  std::wstring header_title;
  if (sub_count == 0) {
    header_title = !description.empty() ? description : std::wstring(ctrl->tr(L"工具调用", L"Tool call"));
  } else if (shared_act.has_value()) {
    header_title = std::wstring(localizeSubCallActivity(*shared_act, ctrl->isEnglish()));
  } else {
    header_title = std::wstring(ctrl->tr(L"工具调用", L"Tool call"));
  }

  const std::wstring_view state_detail =
      item.is_error ? ctrl->tr(L"失败", L"Failed")
                    : (item.interrupted ? ctrl->tr(L"已停止", L"Stopped") : std::wstring_view{});
  const el::TokenId state_tok = item.is_error ? el::Tk::kColorDanger : warnLabelToken();

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(row_lh)
            .gapSize(6.f)
            .alignItems(el::Align::Center)
            .clipContent()
            .cursorShape(collapsible ? el::CursorShape::Hand : el::CursorShape::Arrow),
        makeHoverClickHandler(prog_hover, collapsible, [ctrl, id = item.stable_id]() {
          ctrl->toggleItemCollapsed(id);
        }),
        [&]() {
          const float ic_sz = 14.f + delta;
          renderCrossFadeSlotChevron(
              collapsible && (hot || expanded), expanded, ic_sz,
              [shared_act, sub_count, ic_sz, fg]() {
                if (sub_count > 0 && shared_act.has_value()) {
                  renderSubCallActivityIcon(*shared_act, ic_sz, fg);
                } else {
                  renderDshIcon(DshIcon::HubOutline, ic_sz, fg);
                }
              },
              fg, false);

          if (running) {
            std::wstring live_txt = header_title;
            if (sub_count > 1) live_txt += L" ×" + std::to_wstring(sub_count);
            if (sub_count > 0 && !description.empty()) live_txt += L" · " + description;
            el::ui::TextShimmerProps sh;
            sh.text = live_txt;
            sh.active = true;
            sh.fontSize = secondary_fs;
            sh.weight = 400;
            sh.baseColor = fg;
            sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
            el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
          } else {
            el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
            tf.size = secondary_fs;
            tf.weight = 400;
            tf.lineHeight = row_lh;
            if (sub_count == 0) {
              const float max_title_w = std::max(120.f, resolveChatContentWidth(ctrl) - 120.f);
              el::ui::TextProps tp{header_title, el::Tk::kFontBase, title_tok};
              tp.fontSpec = &tf;
              tp.maxLines = 1;
              tp.ellipsis = true;
              el::ui::Text(tp, state_detail.empty() ? el::Mod().growWeight(1.f) : el::Mod().maxSize(max_title_w, row_lh));
            } else {
              const float title_w = std::ceil(el::measureText(header_title, tf, 1000.f, false).w) + 1.f;
              el::ui::TextProps tp{header_title, el::Tk::kFontBase, title_tok};
              tp.fontSpec = &tf;
              tp.wrap = false;
              el::ui::Text(tp, el::Mod().fixedWidth(title_w));

              if (sub_count > 1) {
                const std::wstring cnt_s = L"×" + std::to_wstring(sub_count);
                el::FontSpec cf = el::Tok::font(el::Tk::kFontMono);
                cf.size = secondary_fs;
                cf.weight = 400;
                cf.lineHeight = row_lh;
                const float cnt_w = std::ceil(el::measureText(cnt_s, cf, 1000.f, false).w) + 1.f;
                el::ui::Box(el::Mod().fixedWidth(cnt_w + 5.f).padding(5.f, 0.f, 0.f, 0.f).alignItems(el::Align::Center), [&]() {
                  el::ui::TextProps cp{cnt_s, el::Tk::kFontMono, captionLabelToken()};
                  cp.fontSpec = &cf;
                  cp.wrap = false;
                  el::ui::Text(cp);
                });
              }

              if (!description.empty()) {
                renderSepDot(pal);
                el::ui::TextProps dp{description, el::Tk::kFontBase, title_tok};
                dp.fontSpec = &tf;
                dp.maxLines = 1;
                dp.ellipsis = true;
                el::ui::Text(dp, el::Mod().growWeight(1.f));
              }
            }

            if (!state_detail.empty()) {
              renderSepDot(pal);
              const float st_w = std::ceil(el::measureText(std::wstring(state_detail), tf, 1000.f, false).w) + 1.f;
              el::ui::TextProps sp{state_detail, el::Tk::kFontBase, state_tok};
              sp.fontSpec = &tf;
              sp.wrap = false;
              el::ui::Text(sp, el::Mod().fixedWidth(st_w));
            }
          }
        });

    renderAnimatedDisclosure(expanded, [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().padding(22.f + delta, 4.f, 0.f, 2.f).gapSize(8.f), [&]() {
        el::ui::Box(el::Mod().fixedWidth(0.5f).fillMaxHeight().background(pal.border_hairline));
        el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
          el::ui::Key(0x7001u, [&]() {
            renderSingleToolRow(ctrl, item, pal, body_fs, secondary_fs, true, source_open.get(),
                                [source_open]() mutable { source_open.set(!source_open.peek()); });
          });
          el::ui::Key(0x7002u, [&]() { renderPtcSubCallsList(ctrl, item, pal, body_fs, secondary_fs); });
        });
      });
    });

    if (item.tool_has_plan_review && item.hasToolMeta()) {
      const nlohmann::json meta = item.parseToolMeta();
      if (meta.contains("planReview") && meta["planReview"].is_object()) {
        el::ui::Box(el::Mod().fillMaxWidth().padding(4.f, 6.f, 0.f, 4.f), [&]() {
          renderPlanApprovalCard(ctrl, meta["planReview"], pal, body_fs);
        });
      }
    }
  });
}

}  // namespace

void renderDiffStatBadges(int added,
                          int removed,
                          float font_size,
                          bool highlighted,
                          bool show_zero,
                          int weight,
                          float left_pad) {
  if (added <= 0 && removed <= 0) return;
  el::FontSpec df = el::Tok::font(el::Tk::kFontMono);
  df.size = font_size;
  df.weight = weight;
  df.lineHeight = 0.f;
  const bool has_add = show_zero || added > 0;
  const bool has_del = show_zero || removed > 0;
  const std::wstring add_s = has_add ? (L"+" + std::to_wstring(added)) : std::wstring{};
  const std::wstring del_s = has_del ? (L"-" + std::to_wstring(removed)) : std::wstring{};
  float total_w = left_pad;
  if (has_add) total_w += std::ceil(el::measureText(add_s, df, 1000.f, false).w);
  if (has_del) total_w += std::ceil(el::measureText(del_s, df, 1000.f, false).w);
  if (has_add && has_del) total_w += 4.f;
  // 显式锁定自然宽度，防止外层 Row 在路径超长时压缩 Diff 统计数字
  el::ui::Row(
      el::Mod().fixedWidth(total_w + 1.f).padding(left_pad, 0.f, 0.f, 0.f).gapSize(4.f).alignItems(el::Align::Center),
      [&]() {
        if (has_add) {
          el::ui::TextProps tp{add_s, el::Tk::kFontMono,
                               highlighted ? el::Tk::kColorSuccess : el::Tk::kColorTextPlaceholder};
          tp.fontSpec = &df;
          tp.wrap = false;
          el::ui::Text(tp);
        }
        if (has_del) {
          el::ui::TextProps tp{del_s, el::Tk::kFontMono,
                               highlighted ? el::Tk::kColorDanger : el::Tk::kColorTextPlaceholder};
          tp.fontSpec = &df;
          tp.wrap = false;
          el::ui::Text(tp);
        }
      });
}

void renderToolCallItem(const std::shared_ptr<AppController>& ctrl,
                        const ChatDisplayItem& item,
                        const DshPalette& pal,
                        float body_fs,
                        float secondary_fs) {
  const std::string& card_type = item.tool_card_type;
  if (card_type == "workflow" || item.tool_name == L"workflow" || item.tool_name == L"run_workflow") {
    renderWorkflowRunCard(ctrl, item, pal);
    return;
  }
  if (item.tool_name == L"computer_use" || item.tool_name == L"cua" || card_type == "computer_use_screenshot") {
    renderCuaActionItem(ctrl, item, pal, body_fs, secondary_fs);
    return;
  }
  if ((card_type == "ptc" || item.tool_variant == ToolVariant::Code) && card_type != "plan_review") {
    renderProgramCallItem(ctrl, item, pal, body_fs, secondary_fs);
    return;
  }
  renderSingleToolRow(ctrl, item, pal, body_fs, secondary_fs, false, !item.collapsed,
                      [ctrl, id = item.stable_id]() { ctrl->toggleItemCollapsed(id); });
}

}  // namespace dsh::ui
