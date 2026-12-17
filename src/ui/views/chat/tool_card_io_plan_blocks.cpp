#include "ui/views/chat/tool_card_blocks.h"

#include "base/utf.h"
#include "ui/widgets/view_common.h"

#include <string>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

// 渲染统一 IO 卡片的单段行（左侧 caption 标签 + 右侧限高 150px 等宽滚动区，复用至 IN/OUT 与 KV 详情卡）
void renderIoSectionRow(const std::shared_ptr<AppController>& ctrl,
                        std::wstring_view label,
                        const std::wstring& content,
                        bool is_error,
                        bool show_empty_placeholder,
                        const DshPalette& pal,
                        float code_fs,
                        float io_lh) {
  el::ui::Row(el::Mod().fillMaxWidth().padding(16.f, 12.f).gapSize(14.f).alignItems(el::Align::Start), [&]() {
    el::FontSpec lf = el::Tok::font(el::Tk::kFontMono);
    lf.size = code_fs;
    lf.weight = 400;
    lf.lineHeight = io_lh;
    el::ui::TextProps lp{label, el::Tk::kFontMono, captionLabelToken()};
    lp.fontSpec = &lf;
    lp.wrap = false;
    el::ui::Text(lp, el::Mod().fixedWidth(28.f));

    el::ui::Box(el::Mod().growWeight(1.f), [&]() {
      if (content.empty()) {
        if (!show_empty_placeholder) return;
        el::FontSpec nf = el::Tok::font(el::Tk::kFontMono);
        nf.size = code_fs;
        nf.weight = 400;
        nf.lineHeight = io_lh;
        el::ui::TextProps np{ctrl->tr(L"无输出", L"No output"), el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
        np.fontSpec = &nf;
        el::ui::Text(np);
      } else {
        (void)renderBoundedScrollContainer(
            150.f, false, pal.bg_subtle, 0.f, 0.f, 0.f,
            [&]() {
              el::FontSpec bf = el::Tok::font(el::Tk::kFontMono);
              bf.size = code_fs;
              bf.weight = 400;
              bf.lineHeight = io_lh;
              el::ui::TextProps bp{content, el::Tk::kFontMono,
                                   is_error ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary};
              bp.fontSpec = &bf;
              bp.selectable = true;
              el::ui::Text(bp, el::Mod().fillMaxWidth());
            });
      }
    });
  });
}

}  // namespace

// 渲染方案审批卡片（标题、审阅状态徽章、侧边栏展开入口及完整 Markdown 正文）
void renderPlanApprovalCard(const std::shared_ptr<AppController>& ctrl,
                            const nlohmann::json& pr,
                            const DshPalette& pal,
                            float body_fs) {
  const std::wstring plan_title = utf::utf8ToWide(safeJsonStr(pr, "title", "Implementation Plan"));
  const std::wstring plan_md = utf::utf8ToWide(safeJsonStr(pr, "plan"));
  std::string status = safeJsonStr(pr, "decision");
  if (status.empty()) status = safeJsonStr(pr, "status");
  const std::wstring feedback = utf::utf8ToWide(safeJsonStr(pr, "feedback"));

  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_surface)
          .border(pal.border_card, 1.f)
          .radius(16.f)
          .padding(16.f, 14.f)
          .gapSize(10.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::FontSpec ptf = el::Tok::font(el::Tk::kFontBase);
          ptf.size = 14.5f;
          ptf.weight = 600;
          el::ui::TextProps ptp{plan_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          ptp.fontSpec = &ptf;
          ptp.maxLines = 1;
          ptp.ellipsis = true;
          el::ui::Text(ptp, el::Mod().growWeight(1.f));

          if (!status.empty()) {
            el::ui::TagProps st;
            st.size = el::ControlSize::Sm;
            st.effect = el::ui::TagEffect::Plain;
            if (status == "approved" || status == "accept" || status == "accepted") {
              st.text = ctrl->tr(L"已批准", L"Approved");
              st.type = 1;
            } else if (status == "rejected" || status == "denied" || status == "deny") {
              st.text = ctrl->tr(L"已拒绝", L"Rejected");
              st.type = 3;
            } else {
              st.text = ctrl->tr(L"已反馈修改", L"Revision requested");
              st.type = 2;
            }
            el::ui::Tag(st);
          }

          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(4.f)
                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              pal.bg_subtle, pal.bg_hover, 6.f, pal.border_hairline, 0.5f,
              el::ui::makeClickHandler([ctrl, plan_title, plan_md]() {
                ctrl->openPlanInDock(plan_title, plan_md);
              }),
              [&]() {
                renderDshIcon(DshIcon::PanelRight, 12.f, pal.text_secondary);
                el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                bf.size = 11.5f;
                el::ui::TextProps bp{ctrl->tr(L"在侧边栏打开", L"Open in sidebar"),
                                     el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                bp.fontSpec = &bf;
                el::ui::Text(bp);
              });
        });

        if (!feedback.empty()) {
          el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
          ff.size = 12.5f;
          const std::wstring fb_txt = std::wstring(ctrl->tr(L"审阅意见：", L"Feedback: ")) + feedback;
          el::ui::TextProps fp{fb_txt, el::Tk::kFontBase, el::Tk::kColorWarning};
          fp.fontSpec = &ff;
          el::ui::Text(fp, el::Mod().fillMaxWidth());
        }

        el::ui::MarkdownProps mp;
        mp.markdown = plan_md;
        mp.fontSize = body_fs;
        mp.selectable = true;
        mp.enableGfm = true;
        mp.enableLatex = true;
        mp.enableMermaid = true;
        mp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
        el::ui::Markdown(mp, el::Mod().fillMaxWidth());
      });
}

// 渲染历史向用户提问卡片（高亮已选选项与补充回答）
void renderAskQuestionHistoryCard(const std::shared_ptr<AppController>& ctrl,
                                  const ChatDisplayItem& item,
                                  const DshPalette& pal) {
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_surface)
          .border(pal.border_l1, 1.f)
          .radius(14.f)
          .padding(14.f, 12.f)
          .gapSize(10.f),
      [&]() {
        for (size_t qi = 0; qi < item.questions.size(); ++qi) {
          const auto& q = item.questions[qi];
          el::ui::Key(static_cast<uint64_t>(qi + 1), [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
              if (!q.header.empty()) {
                el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                hf.size = 11.f;
                hf.weight = 600;
                el::ui::TextProps hp{q.header, el::Tk::kFontBase, el::Tk::kColorPrimary};
                hp.fontSpec = &hf;
                el::ui::Text(hp);
              }
              el::FontSpec qf = el::Tok::font(el::Tk::kFontBase);
              qf.size = 13.f;
              qf.weight = 500;
              el::ui::TextProps qp{q.question, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              qp.fontSpec = &qf;
              el::ui::Text(qp, el::Mod().fillMaxWidth());

              for (size_t oi = 0; oi < q.options.size(); ++oi) {
                const auto& opt = q.options[oi];
                el::ui::Row(
                    el::Mod()
                        .fillMaxWidth()
                        .background(opt.selected ? pal.accent_soft : pal.bg_subtle)
                        .border(opt.selected ? pal.accent : pal.border_l1, 1.f)
                        .radius(10.f)
                        .padding(10.f, 6.f)
                        .gapSize(8.f)
                        .alignItems(el::Align::Center),
                    [&]() {
                      renderVecIcon(opt.selected ? L"check-circle" : L"circle", 13.f,
                                    opt.selected ? pal.accent : pal.text_muted);
                      el::ui::Column(el::Mod().growWeight(1.f).gapSize(1.f), [&]() {
                        el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                        lf.size = 12.5f;
                        lf.weight = opt.selected ? 600 : 400;
                        el::ui::TextProps lp{opt.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        lp.fontSpec = &lf;
                        el::ui::Text(lp);
                        if (!opt.description.empty()) {
                          el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                          df.size = 11.5f;
                          el::ui::TextProps dp{opt.description, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                          dp.fontSpec = &df;
                          el::ui::Text(dp, el::Mod().fillMaxWidth());
                        }
                      });
                    });
              }

              if (!q.custom_answer.empty()) {
                const std::wstring custom_lbl =
                    std::wstring(ctrl->tr(L"补充回答：", L"Answer: ")) + q.custom_answer;
                el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                cf.size = 12.f;
                el::ui::TextProps cp{custom_lbl, el::Tk::kFontBase, el::Tk::kColorPrimary};
                cp.fontSpec = &cf;
                el::ui::Text(cp);
              }
            });
          });
        }
      });
}

// 渲染通用 IN/OUT 工具详情卡片（单行紧凑 JSON 自动缩进美化）
void renderIoCardBlock(const std::shared_ptr<AppController>& ctrl,
                       const std::wstring& args_w,
                       const std::wstring& out_w,
                       bool is_error,
                       bool tool_done,
                       const DshPalette& pal) {
  if (args_w.empty() && out_w.empty() && !tool_done) return;
  const float code_fs = static_cast<float>(ctrl->codeFontSizePx());
  const float io_lh = 16.f + (code_fs - 11.f);

  std::wstring pretty_args = args_w;
  if (args_w.size() >= 2 && (args_w.front() == L'{' || args_w.front() == L'[') &&
      args_w.find(L'\n') == std::wstring::npos && args_w.size() <= 16384) {
    try {
      const auto pj = nlohmann::json::parse(utf::wideToUtf8(args_w));
      pretty_args = utf::utf8ToWide(pj.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
    } catch (...) {}
  }

  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_l1, 0.5f)
          .radius(16.f)
          .clipContent(),
      [&]() {
        if (!pretty_args.empty()) {
          renderIoSectionRow(ctrl, ctrl->tr(L"输入", L"IN"), pretty_args, false, false, pal, code_fs, io_lh);
        }
        if (!pretty_args.empty() && (!out_w.empty() || tool_done)) {
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
        }
        if (!out_w.empty() || tool_done) {
          renderIoSectionRow(ctrl, ctrl->tr(L"输出", L"OUT"), out_w, is_error, true, pal, code_fs, io_lh);
        }
      });
}

// 渲染结构化标量参数键值摘要卡（带右上角悬停 Inspect 胶囊，非简单标量时回退标准 IO 卡）
bool renderSplitIoToolBlock(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const std::wstring& args_w,
                            const std::wstring& out_w,
                            const DshPalette& pal,
                            bool scope_hovered,
                            std::function<void()> on_inspect) {
  std::vector<std::pair<std::wstring, std::wstring>> kv_rows;
  if (!item.tool_args_utf8.empty() && item.tool_args_utf8.front() == '{') {
    try {
      const auto j = nlohmann::json::parse(item.tool_args_utf8);
      if (j.is_object() && !j.empty() && j.size() <= 8) {
        bool all_scalar = true;
        for (auto it = j.begin(); it != j.end(); ++it) {
          if (it.value().is_object() || it.value().is_array()) {
            all_scalar = false;
            break;
          }
          std::wstring val;
          if (it.value().is_string()) val = utf::utf8ToWide(it.value().get<std::string>());
          else if (it.value().is_boolean()) val = it.value().get<bool>() ? L"true" : L"false";
          else if (it.value().is_number()) val = utf::utf8ToWide(it.value().dump());
          if (!val.empty() && val.size() <= 240) {
            kv_rows.emplace_back(utf::utf8ToWide(it.key()), std::move(val));
          }
        }
        if (!all_scalar) kv_rows.clear();
      }
    } catch (...) {}
  }

  if (kv_rows.empty()) {
    renderIoCardBlock(ctrl, args_w, out_w, item.is_error, item.tool_done && !item.interrupted, pal);
    return false;
  }

  const float code_fs = static_cast<float>(ctrl->codeFontSizePx());
  const float io_lh = 16.f + (code_fs - 11.f);
  const bool has_inspect = static_cast<bool>(on_inspect);

  el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_subtle)
            .border(pal.border_l1, 0.5f)
            .radius(16.f)
            .clipContent(),
        [&]() {
          el::ui::Column(
              el::Mod().fillMaxWidth().padding(14.f, 10.f, has_inspect ? 88.f : 14.f, 10.f).gapSize(4.f),
              [&]() {
                for (const auto& [k, v] : kv_rows) {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Start), [&]() {
                    el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
                    kf.size = 13.f;
                    kf.weight = 400;
                    kf.lineHeight = 20.f;
                    el::ui::TextProps kp{k, el::Tk::kFontBase, captionLabelToken()};
                    kp.fontSpec = &kf;
                    el::ui::Text(kp, el::Mod().minSize(72.f, 0.f));

                    el::FontSpec vf = el::Tok::font(el::Tk::kFontBase);
                    vf.size = 13.f;
                    vf.weight = 400;
                    vf.lineHeight = 20.f;
                    el::ui::TextProps vp{v, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                    vp.fontSpec = &vf;
                    vp.selectable = true;
                    el::ui::Text(vp, el::Mod().growWeight(1.f));
                  });
                }
              });

          if (!out_w.empty() || (item.tool_done && !item.interrupted)) {
            el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
            renderIoSectionRow(ctrl, ctrl->tr(L"输出", L"OUT"), out_w, item.is_error, true, pal, code_fs, io_lh);
          }
        });

    if (has_inspect && scope_hovered) {
      el::EmitSpec overlay;
      overlay.kind = el::ComponentKind::Box;
      overlay.layout = el::LayoutKind::Row;
      overlay.hitTestable = false;
      el::Emit(overlay,
               el::Mod().fillMaxWidth().padding(0.f, 12.f, 12.f, 0.f)
                   .justifyContent(el::Justify::End).alignItems(el::Align::Start),
               [&]() { renderInspectPill(ctrl, pal, std::move(on_inspect)); });
    }
  });
  return true;
}

}  // namespace dsh::ui
