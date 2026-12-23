#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "el/editor/diff.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace dsh::ui {

namespace {

// 格式化压缩摘要 Token 数量（<1000 显示精确值，>=1000 显示一位小数 K）
std::wstring formatTokenCount(int64_t tokens) {
  if (tokens < 1000) {
    return std::to_wstring(tokens) + L" tok";
  }
  const int64_t tenths = (tokens + 50) / 100;
  return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10) + L"K tok";
}

// 渲染拆分父路径与末级文件名的简洁路径标签
void renderReviewPathLabel(std::wstring_view rel_path) {
  std::wstring norm(rel_path);
  std::wstring prefix;
  std::wstring leaf = norm;
  const size_t pos = norm.find_last_of(L"\\/");
  if (pos != std::wstring::npos && pos + 1 < norm.size()) {
    prefix = norm.substr(0, pos + 1);
    leaf = norm.substr(pos + 1);
  }
  if (prefix.size() > 28) prefix = L"…" + prefix.substr(prefix.size() - 27);

  el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
  pf.size = 12.f;
  pf.weight = 400;
  el::FontSpec lf = pf;
  lf.weight = 500;

  el::ui::Row(el::Mod().alignItems(el::Align::Center).clipContent(), [&]() {
    if (!prefix.empty()) {
      el::ui::TextProps tp{prefix, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      tp.fontSpec = &pf;
      tp.maxLines = 1;
      tp.wrap = false;
      el::ui::Text(tp);
    }
    el::ui::TextProps lp{leaf, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    lp.fontSpec = &lf;
    lp.maxLines = 1;
    lp.ellipsis = true;
    lp.wrap = false;
    el::ui::Text(lp);
  });
}

// 开启自动换行时的等宽换行差异渲染（支持并排双栏与统一单栏，含 +/- 色带与行号）
void renderWrappedDiffBody(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const el::editor::DiffResult& diff,
                           bool side_by_side) {
  const std::wstring code_font = ctrl->resolvedCodeFontFamilyW();
  el::FontSpec mono = el::Tok::font(el::Tk::kFontMono);
  if (!code_font.empty()) mono.family = code_font.c_str();
  mono.size = static_cast<float>(ctrl->codeFontSizePx());
  el::FontSpec num_font = mono;
  num_font.size = std::max(10.5f, mono.size - 1.f);

  const el::Color add_bg = pal.file_diff_add_bg;
  const el::Color del_bg = pal.file_diff_del_bg;
  const el::Color add_mk = pal.file_diff_add_marker;
  const el::Color del_mk = pal.file_diff_del_marker;
  const el::Color empty_bg = ctrl->isDarkTheme() ? el::Color(0x14FFFFFFu) : el::Color(0x0A000000u);

  el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 4.f), [&]() {
      for (size_t i = 0; i < diff.rows.size(); ++i) {
        const auto& row = diff.rows[i];
        if (side_by_side) {
          const bool left_del = (row.kind == el::editor::DiffRowKind::Removed ||
                                 row.kind == el::editor::DiffRowKind::Modified);
          const bool right_add = (row.kind == el::editor::DiffRowKind::Added ||
                                  row.kind == el::editor::DiffRowKind::Modified);
          el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Stretch), [&]() {
            // 左栏（修改前，增删行左侧带 3px 原版 marker 条）
            el::ui::Row(
                el::Mod()
                    .growWeight(1.f)
                    .alignItems(el::Align::Stretch)
                    .background(row.leftLine == 0 ? empty_bg : (left_del ? del_bg : el::Color(0u))),
                [&]() {
                  el::ui::Box(el::Mod().fixedWidth(3.f).background(
                      (row.leftLine > 0 && left_del) ? del_mk : el::Color(0u)));
                  el::ui::Row(el::Mod().growWeight(1.f).padding(5.f, 2.f).gapSize(6.f), [&]() {
                    const std::wstring ln = row.leftLine > 0 ? std::to_wstring(row.leftLine) : std::wstring{};
                    el::ui::TextProps np{ln, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    np.fontSpec = &num_font;
                    np.maxLines = 1;
                    el::ui::Text(np, el::Mod().fixedWidth(34.f));

                    const std::wstring wtxt = utf::utf8ToWide(row.leftText);
                    el::ui::TextProps cp{
                        wtxt.empty() ? std::wstring_view(L" ") : std::wstring_view(wtxt),
                        el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                    cp.fontSpec = &mono;
                    cp.wrap = true;
                    el::ui::Text(cp, el::Mod().growWeight(1.f));
                  });
                });

            el::ui::Box(el::Mod().fixedWidth(1.f).background(pal.border_l1));

            // 右栏（修改后，新增行左侧带 3px 原版 marker 条）
            el::ui::Row(
                el::Mod()
                    .growWeight(1.f)
                    .alignItems(el::Align::Stretch)
                    .background(row.rightLine == 0 ? empty_bg : (right_add ? add_bg : el::Color(0u))),
                [&]() {
                  el::ui::Box(el::Mod().fixedWidth(3.f).background(
                      (row.rightLine > 0 && right_add) ? add_mk : el::Color(0u)));
                  el::ui::Row(el::Mod().growWeight(1.f).padding(5.f, 2.f).gapSize(6.f), [&]() {
                    const std::wstring ln = row.rightLine > 0 ? std::to_wstring(row.rightLine) : std::wstring{};
                    el::ui::TextProps np{ln, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    np.fontSpec = &num_font;
                    np.maxLines = 1;
                    el::ui::Text(np, el::Mod().fixedWidth(34.f));

                    const std::wstring wtxt = utf::utf8ToWide(row.rightText);
                    el::ui::TextProps cp{
                        wtxt.empty() ? std::wstring_view(L" ") : std::wstring_view(wtxt),
                        el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                    cp.fontSpec = &mono;
                    cp.wrap = true;
                    el::ui::Text(cp, el::Mod().growWeight(1.f));
                  });
                });
          });
        } else {
          auto emitUnifiedLine = [&](size_t lno, size_t rno, const wchar_t* sign,
                                     const std::string& utf8_txt, el::Color bg, el::Color marker,
                                     el::TokenId sign_tok) {
            el::ui::Row(
                el::Mod().fillMaxWidth().alignItems(el::Align::Stretch).background(bg),
                [&]() {
                  el::ui::Box(el::Mod().fixedWidth(3.f).background(marker));
                  el::ui::Row(el::Mod().growWeight(1.f).padding(6.f, 2.f).gapSize(6.f), [&]() {
                    const std::wstring lstr = lno > 0 ? std::to_wstring(lno) : std::wstring{};
                    const std::wstring rstr = rno > 0 ? std::to_wstring(rno) : std::wstring{};
                    el::ui::TextProps lp{lstr, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    lp.fontSpec = &num_font;
                    lp.maxLines = 1;
                    el::ui::Text(lp, el::Mod().fixedWidth(32.f));

                    el::ui::TextProps rp{rstr, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    rp.fontSpec = &num_font;
                    rp.maxLines = 1;
                    el::ui::Text(rp, el::Mod().fixedWidth(32.f));

                    el::ui::TextProps sp{sign, el::Tk::kFontMono, sign_tok};
                    sp.fontSpec = &mono;
                    sp.maxLines = 1;
                    el::ui::Text(sp, el::Mod().fixedWidth(12.f));

                    const std::wstring wtxt = utf::utf8ToWide(utf8_txt);
                    el::ui::TextProps cp{
                        wtxt.empty() ? std::wstring_view(L" ") : std::wstring_view(wtxt),
                        el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                    cp.fontSpec = &mono;
                    cp.wrap = true;
                    el::ui::Text(cp, el::Mod().growWeight(1.f));
                  });
                });
          };

          if (row.kind == el::editor::DiffRowKind::Equal) {
            emitUnifiedLine(row.leftLine, row.rightLine, L" ", row.rightText, el::Color(0u),
                            el::Color(0u), el::Tk::kColorTextPlaceholder);
          } else {
            if (row.leftLine > 0) {
              emitUnifiedLine(row.leftLine, 0, L"-", row.leftText, del_bg, del_mk, el::Tk::kColorDanger);
            }
            if (row.rightLine > 0) {
              emitUnifiedLine(0, row.rightLine, L"+", row.rightText, add_bg, add_mk, el::Tk::kColorSuccess);
            }
          }
        }
      }
    });
  });
}

}  // namespace

void renderCompactionPreviewDockTab(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    const el::dock::DockTab& tab) {
  const auto* state = ctrl->findCompactionPreview(tab.contentId);
  if (!state) return;

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(38.f)
            .padding(14.f, 0.f, 10.f, 0.f)
            .gapSize(10.f)
            .alignItems(el::Align::Center),
        [&]() {
          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 13.f;
          tf.weight = 600;
          el::ui::TextProps tp{state->title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          tp.fontSpec = &tf;
          el::ui::Text(tp);

          if (state->shadowed_event_count > 0 || state->shadowed_tokens > 0) {
            std::wstring meta_txt;
            if (state->shadowed_event_count > 0) {
              meta_txt += std::to_wstring(state->shadowed_event_count) +
                          std::wstring(ctrl->tr(L" 条事件", L" events"));
            }
            if (state->shadowed_tokens > 0) {
              if (!meta_txt.empty()) meta_txt += L" · ";
              meta_txt += formatTokenCount(state->shadowed_tokens);
            }
            el::ui::TagProps tag;
            tag.text = meta_txt;
            tag.size = el::ControlSize::Sm;
            tag.round = true;
            tag.effect = el::ui::TagEffect::Plain;
            el::ui::Tag(tag);
          }

          el::ui::Box(el::Mod().growWeight(1.f));

          renderDshTooltip(
              ctrl->tr(L"复制摘要", L"Copy summary"),
              el::Placement::BelowEnd,
              [&]() {
                renderSmallIconBtn(
                    28.f,
                    [&]() { renderDshIcon(DshIcon::Copy, 14.f, pal.text_secondary); },
                    [ctrl, cid = tab.contentId]() {
                      if (const auto* cur = ctrl->findCompactionPreview(cid)) {
                        ctrl->copyTextWithToast(cur->summary_markdown,
                                                std::wstring(ctrl->tr(L"已复制摘要", L"Summary copied")));
                      }
                    });
              },
              {}, 500);
        });

    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));

    el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().padding(20.f, 16.f), [&]() {
        if (state->summary_markdown.empty()) {
          el::ui::TextProps ep{ctrl->tr(L"该压缩节点未附带详细摘要文本。",
                                        L"No summary markdown recorded on this checkpoint."),
                               el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          el::ui::Text(ep);
          return;
        }
        el::ui::MarkdownProps mp;
        mp.markdown = state->summary_markdown;
        mp.fontSize = ctrl->resolvedBodyFontSize();
        mp.selectable = true;
        mp.enableGfm = true;
        mp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
        el::ui::Markdown(mp, el::Mod().fillMaxWidth());
      });
    });
  });
}

void renderTurnDiffReviewDockTab(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 const el::dock::DockTab& tab) {
  const auto* state = ctrl->findTurnDiffReview(tab.contentId);
  if (!state || state->files.empty()) return;

  const size_t sel_idx = std::min(state->selected_file_idx, state->files.size() - 1);
  const ChangedFileEntry& cur = state->files[sel_idx];
  const bool one_sided = cur.is_new || cur.is_deleted ||
                         (cur.diff_before_utf8.empty() != cur.diff_after_utf8.empty());

  auto file_menu_open = el::ui::UseState(false);
  auto split_rot_anim = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
      1u, []() { return std::make_shared<SmoothTransition>(); });
  // 对齐原版 ReviewView：并排(0°) 与 单栏(90°) 之间 180ms 平滑旋转
  const float split_rot_deg =
      stepSmoothTransition(split_rot_anim, state->side_by_side ? 0.f : 90.f, 180.0);

  struct DiffMemo {
    std::wstring key;
    std::string before_utf8;
    std::string after_utf8;
    std::wstring left_w;
    std::wstring right_w;
    el::editor::DiffResult diff_result;
    bool has_diff_result = false;
  };
  auto memo_holder = el::ui::UseState(std::make_shared<DiffMemo>());
  auto memo = memo_holder.peek();
  const std::wstring cur_key = tab.contentId + L"#" + std::to_wstring(sel_idx) + L":" + cur.rel_path;
  if (memo->key != cur_key || memo->before_utf8 != cur.diff_before_utf8 ||
      memo->after_utf8 != cur.diff_after_utf8) {
    memo->key = cur_key;
    memo->before_utf8 = cur.diff_before_utf8;
    memo->after_utf8 = cur.diff_after_utf8;
    memo->left_w = utf::utf8ToWide(cur.diff_before_utf8);
    memo->right_w = utf::utf8ToWide(cur.diff_after_utf8);
    memo->has_diff_result = false;
  }

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    // 交付物评审文件动作插件槽位
    ctrl->uiPluginHost().renderSeat(pal, "deliverables.review.file.actions", 28.f);
    // 顶部 38px 工具栏（对齐原版 ReviewView：文件下拉选择器 + +/- 计数 + 90° 旋转分栏图标 + 自动换行 + 打开）
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(38.f)
            .padding(10.f, 0.f, 8.f, 0.f)
            .gapSize(6.f)
            .alignItems(el::Align::Center),
        [&]() {
          // 1. 左侧文件下拉选择器（多文件时弹出含 +N -M 统计的文件列表，单文件直接展示路径）
          if (state->files.size() > 1) {
            el::ui::PopoverProps fpp;
            fpp.placement = el::Placement::BelowStart;
            fpp.width = 320.f;
            fpp.showArrow = false;
            fpp.paddingX = 6.f;
            fpp.paddingY = 6.f;
            fpp.customBg = pal.bg_elevated;
            fpp.onOpenChange = [file_menu_open](bool o) { file_menu_open.set(o); };
            el::ui::Popover(
                fpp,
                [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fixedHeight(28.f)
                          .maxSize(320.f, 28.f)
                          .padding(8.f, 0.f)
                          .gapSize(6.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      file_menu_open.get() ? pal.bg_hover : el::Color(0u), pal.bg_hover,
                      8.f, el::Color(0u), 0.f, {},
                      [&]() {
                        renderFileTypeBadge(cur.rel_path, 14.f);
                        renderReviewPathLabel(cur.rel_path);
                        renderAnimatedChevron(file_menu_open.get(), 11.f, pal.text_tertiary);
                      });
                },
                [&]() {
                  el::ui::Scroll(
                      el::ui::ScrollProps{}, el::Mod().fillMaxWidth().maxSize(320.f, 280.f),
                      [&]() {
                        el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                          el::FontSpec sf = el::Tok::font(el::Tk::kFontMono);
                          sf.size = 11.f;
                          sf.weight = 600;
                          for (size_t i = 0; i < state->files.size(); ++i) {
                            const auto& f = state->files[i];
                            const bool is_sel = (i == sel_idx);
                            el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                              renderHoverSurface(
                                  el::LayoutKind::Row,
                                  el::Mod()
                                      .fillMaxWidth()
                                      .fixedHeight(30.f)
                                      .padding(8.f, 0.f)
                                      .gapSize(6.f)
                                      .alignItems(el::Align::Center)
                                      .cursorShape(el::CursorShape::Hand),
                                  is_sel ? pal.bg_active : el::Color(0u),
                                  is_sel ? pal.bg_active : pal.bg_hover,
                                  8.f, el::Color(0u), 0.f,
                                  [ctrl, cid = tab.contentId, i](el::Event& ev) {
                                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                      ctrl->selectTurnDiffFile(cid, i);
                                      ev.stop();
                                      return true;
                                    }
                                    return false;
                                  },
                                  [&]() {
                                    renderFileTypeBadge(f.rel_path, 14.f);
                                    el::ui::Box(el::Mod().growWeight(1.f).clipContent(), [&]() {
                                      renderReviewPathLabel(f.rel_path);
                                    });
                                    if (f.added > 0) {
                                      const std::wstring add_s = L"+" + std::to_wstring(f.added);
                                      el::ui::TextProps ap{add_s, el::Tk::kFontMono, el::Tk::kColorSuccess};
                                      ap.fontSpec = &sf;
                                      el::ui::Text(ap);
                                    }
                                    if (f.removed > 0) {
                                      const std::wstring del_s = L"-" + std::to_wstring(f.removed);
                                      el::ui::TextProps dp{del_s, el::Tk::kFontMono, el::Tk::kColorDanger};
                                      dp.fontSpec = &sf;
                                      el::ui::Text(dp);
                                    }
                                  });
                            });
                          }
                        });
                      });
                });
          } else {
            el::ui::Row(
                el::Mod().fixedHeight(28.f).padding(4.f, 0.f).gapSize(6.f).alignItems(el::Align::Center),
                [&]() {
                  renderFileTypeBadge(cur.rel_path, 14.f);
                  renderReviewPathLabel(cur.rel_path);
                });
          }

          el::ui::Box(el::Mod().growWeight(1.f));

          // 2. 状态标签与 +N -M 变更统计
          if (cur.is_new || cur.is_deleted) {
            el::ui::TagProps st;
            st.text = cur.is_new ? ctrl->tr(L"新增", L"New") : ctrl->tr(L"删除", L"Deleted");
            st.type = cur.is_new ? 1 : 3;
            st.size = el::ControlSize::Sm;
            st.effect = el::ui::TagEffect::Light;
            st.round = true;
            el::ui::Tag(st);
          }
          if (cur.added > 0 || cur.removed > 0) {
            el::FontSpec sf = el::Tok::font(el::Tk::kFontMono);
            sf.size = 11.5f;
            sf.weight = 600;
            el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
              if (cur.added > 0) {
                const std::wstring add_s = L"+" + std::to_wstring(cur.added);
                el::ui::TextProps ap{add_s, el::Tk::kFontMono, el::Tk::kColorSuccess};
                ap.fontSpec = &sf;
                el::ui::Text(ap);
              }
              if (cur.removed > 0) {
                const std::wstring del_s = L"-" + std::to_wstring(cur.removed);
                el::ui::TextProps dp{del_s, el::Tk::kFontMono, el::Tk::kColorDanger};
                dp.fontSpec = &sf;
                el::ui::Text(dp);
              }
            });
          }

          // 3. 右侧纯图标动作区（500ms Tooltip，gap 4px）
          el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
            if (!one_sided) {
              renderDshTooltip(
                  state->side_by_side ? ctrl->tr(L"切换为单栏对比", L"Switch to unified diff")
                                      : ctrl->tr(L"切换为并排对比", L"Switch to side-by-side diff"),
                  el::Placement::BelowEnd,
                  [&]() {
                    renderSmallIconBtn(
                        28.f,
                        [&]() {
                          el::ui::Box(
                              el::Mod()
                                  .fixedWidth(15.f)
                                  .fixedHeight(15.f)
                                  .rotate(split_rot_deg)
                                  .transformOrigin(0.5f, 0.5f)
                                  .alignItems(el::Align::Center)
                                  .justifyContent(el::Justify::Center),
                              [&]() { renderDshIcon(DshIcon::SplitColumns, 15.f, pal.text_secondary); });
                        },
                        [ctrl, cid = tab.contentId]() { ctrl->toggleTurnDiffSideBySide(cid); });
                  },
                  {}, 500);
            }

            renderDshTooltip(
                ctrl->tr(L"自动换行", L"Toggle word wrap"),
                el::Placement::BelowEnd,
                [&]() {
                  renderSmallIconBtn(
                      28.f,
                      [&]() {
                        renderDshIcon(DshIcon::WrapLines, 14.5f,
                                      state->word_wrap ? pal.accent : pal.text_secondary);
                      },
                      [ctrl, cid = tab.contentId]() { ctrl->toggleTurnDiffWordWrap(cid); },
                      state->word_wrap);
                },
                {}, 500);

            renderDshTooltip(
                ctrl->tr(L"在编辑器中打开", L"Open in editor"),
                el::Placement::BelowEnd,
                [&]() {
                  renderSmallIconBtn(
                      28.f,
                      [&]() { renderDshIcon(DshIcon::EditPen, 14.f, pal.text_secondary); },
                      [ctrl, p = cur.rel_path]() { ctrl->openWorkspaceFileInDock(p); });
                },
                {}, 500);

            if (!ctrl->isActiveWorkspaceRemote()) {
              renderDshTooltip(
                  ctrl->tr(L"使用系统默认应用打开", L"Open in default app"),
                  el::Placement::BelowEnd,
                  [&]() {
                    renderSmallIconBtn(
                        28.f,
                        [&]() { renderDshIcon(DshIcon::ExternalLink, 14.f, pal.text_secondary); },
                        [ctrl, p = cur.rel_path]() {
                          std::filesystem::path target(p);
                          if (target.is_relative() && !ctrl->activeWorkspacePath().empty()) {
                            target = std::filesystem::path(ctrl->activeWorkspacePath()) / target;
                          }
                          ctrl->openExternalPath(target.wstring());
                        });
                  },
                  {}, 500);
            }
          });
        });

    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));

    // 主体对比区：关闭换行时走完整语法高亮 CodeDiffView；开启换行时走真折行差异视图
    const bool use_sbs = !one_sided && state->side_by_side;
    if (state->word_wrap) {
      if (!memo->has_diff_result) {
        el::editor::DiffOptions opt;
        opt.computeInlineDiff = false;
        memo->diff_result = el::editor::computeDiff(cur.diff_before_utf8, cur.diff_after_utf8, opt);
        memo->has_diff_result = true;
      }
      renderWrappedDiffBody(ctrl, pal, memo->diff_result, use_sbs);
    } else {
      const std::wstring code_font = ctrl->resolvedCodeFontFamilyW();
      el::ui::CodeDiffProps diff;
      diff.leftText = memo->left_w;
      diff.rightText = memo->right_w;
      diff.leftTitle = ctrl->isEnglish() ? L"Before" : L"修改前";
      diff.rightTitle = ctrl->isEnglish() ? L"After" : L"修改后";
      diff.language = cur.language.empty() ? L"text" : cur.language.c_str();
      diff.fontFamily = code_font.empty() ? L"Cascadia Mono" : code_font.c_str();
      diff.fontSize = static_cast<float>(ctrl->codeFontSizePx());
      diff.lineHeight = std::max(18.f, diff.fontSize * 1.55f);
      diff.sideBySide = use_sbs;
      diff.collapseUnchanged = true;
      diff.contextLines = 4;
      diff.showHeader = false;
      diff.framed = false;
      el::ui::CodeDiffView(diff, el::Mod().fillMaxWidth().growWeight(1.f));
    }
  });
}

}  // namespace dsh::ui
