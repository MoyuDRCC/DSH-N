#include "ui/views/chat/tool_card_blocks.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwctype>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

bool renderWebToolBlock(const std::shared_ptr<AppController>& ctrl,
                        const ChatDisplayItem& item,
                        const std::wstring& /*args_w*/,
                        const std::wstring& out_w,
                        const DshPalette& pal,
                        float body_fs) {
  if (item.tool_variant != ToolVariant::Web) return false;

  // 优先读取原生插件写入的 item.tool_meta_json 结构化载荷，仅在缺失时回退解析 tool_output_utf8
  nlohmann::json parsed;
  bool has_json = false;
  if (item.hasToolMeta()) {
    parsed = item.parseToolMeta();
    has_json = parsed.is_object() && !parsed.empty();
  } else if (!item.tool_output_utf8.empty() &&
             (item.tool_output_utf8.front() == '{' || item.tool_output_utf8.front() == '[')) {
    try {
      parsed = nlohmann::json::parse(item.tool_output_utf8);
      has_json = true;
    } catch (...) {}
  }

  std::wstring req_url;
  if (has_json && parsed.is_object() && parsed.contains("url") && parsed["url"].is_string()) {
    req_url = utf::utf8ToWide(parsed["url"].get<std::string>());
  }
  if (req_url.empty() && !item.tool_args_utf8.empty() && item.tool_args_utf8.front() == '{') {
    try {
      const auto aj = nlohmann::json::parse(item.tool_args_utf8);
      if (aj.is_object() && aj.contains("url") && aj["url"].is_string()) {
        req_url = utf::utf8ToWide(aj["url"].get<std::string>());
      }
    } catch (...) {}
  }

  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_l1, 0.5f)
          .radius(16.f)
          .padding(12.f, 10.f)
          .gapSize(8.f),
      [&]() {
        // WebFetch 顶部 URL + HTTP 状态码 + 截断徽章
        if (!req_url.empty()) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            renderVecIcon(L"globe", 13.5f, pal.accent);
            el::ui::Box(
                el::Mod().growWeight(1.f).cursorShape(el::CursorShape::Hand),
                el::ui::makeClickHandler([ctrl, req_url]() { ctrl->openChatLink(req_url); }),
                [&]() {
                  el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                  uf.size = 12.f;
                  el::ui::TextProps up{req_url, el::Tk::kFontBase, el::Tk::kColorPrimary};
                  up.fontSpec = &uf;
                  up.maxLines = 1;
                  up.ellipsis = true;
                  el::ui::Text(up);
                });

            if (has_json && parsed.is_object()) {
              int status = 0;
              if (auto it = parsed.find("status"); it != parsed.end() && it->is_number_integer()) {
                status = it->get<int>();
              } else if (auto it2 = parsed.find("statusCode"); it2 != parsed.end() && it2->is_number_integer()) {
                status = it2->get<int>();
              }
              if (status > 0) {
                const std::wstring status_w = L"HTTP " + std::to_wstring(status);
                el::ui::TagProps st;
                st.text = status_w;
                st.size = el::ControlSize::Sm;
                st.type = (status >= 200 && status < 300) ? 1 : 3;
                st.effect = el::ui::TagEffect::Plain;
                el::ui::Tag(st);
              }
              if (auto tit = parsed.find("truncated"); tit != parsed.end() && tit->is_boolean() && tit->get<bool>()) {
                el::ui::TagProps trt;
                trt.text = ctrl->tr(L"已截断", L"Truncated");
                trt.size = el::ControlSize::Sm;
                trt.effect = el::ui::TagEffect::Plain;
                el::ui::Tag(trt);
              }
            }
          });
        }

        // WebSearch 结构化结果列表（同时兼容 results 与原版 sources 字段） + 可选答案摘要 Markdown
        const nlohmann::json* search_arr = nullptr;
        if (has_json && parsed.is_object()) {
          if (parsed.contains("results") && parsed["results"].is_array()) search_arr = &parsed["results"];
          else if (parsed.contains("sources") && parsed["sources"].is_array()) search_arr = &parsed["sources"];
        }
        if (search_arr != nullptr) {
          if (parsed.contains("answer") && parsed["answer"].is_string() && !parsed["answer"].get<std::string>().empty()) {
            const std::wstring answer_w = utf::utf8ToWide(parsed["answer"].get<std::string>());
            el::ui::MarkdownProps amp;
            amp.markdown = answer_w;
            amp.fontSize = std::max(12.f, body_fs - 1.f);
            amp.selectable = true;
            amp.enableGfm = true;
            amp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
            el::ui::Markdown(amp, el::Mod().fillMaxWidth());
          }

          // 对齐原版 WebBlock：可滚动有序列表（max-height 320px），链接前导图标 + 14/20 w500 + 13/19 摘要 + 日期
          const auto& arr = *search_arr;
          renderBoundedScrollContainer(
              320.f, true, pal.bg_subtle, 18.f, 4.f, 10.f,
              [&]() {
                int num = 0;
                for (size_t i = 0; i < arr.size(); ++i) {
                  const auto& r = arr[i];
                  if (!r.is_object()) continue;
                  ++num;
                  auto pickStr = [](const nlohmann::json& o, std::initializer_list<const char*> keys) -> std::string {
                    for (const char* k : keys) {
                      auto it = o.find(k);
                      if (it != o.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
                        return it->get<std::string>();
                      }
                    }
                    return {};
                  };
                  const std::wstring r_title = utf::utf8ToWide(pickStr(r, {"title"}));
                  const std::wstring r_url = utf::utf8ToWide(pickStr(r, {"url"}));
                  const std::wstring r_snip = utf::utf8ToWide(pickStr(r, {"snippet", "summary", "content"}));
                  const std::wstring r_date = utf::utf8ToWide(pickStr(r, {"publishedAt", "date", "publishedDate"}));
                  const bool safe_url = r_url.starts_with(L"https://") || r_url.starts_with(L"http://");

                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Start), [&]() {
                    el::FontSpec nf = el::Tok::font(el::Tk::kFontMono);
                    nf.size = 12.f;
                    nf.lineHeight = 20.f;
                    nf.tabularNums = true;
                    const std::wstring num_w = std::to_wstring(num) + L".";
                    el::ui::TextProps np{num_w, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    np.fontSpec = &nf;
                    el::ui::Text(np, el::Mod().minSize(20.f, 0.f));

                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                      el::ui::Row(
                          el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center)
                              .cursorShape(safe_url ? el::CursorShape::Hand : el::CursorShape::Arrow),
                          safe_url ? el::ui::makeClickHandler([ctrl, r_url]() { ctrl->openChatLink(r_url); })
                                   : el::EventFn{},
                          [&]() {
                            renderDshIcon(DshIcon::ExternalLink, 13.f, pal.accent);
                            el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                            tf.size = 14.f;
                            tf.lineHeight = 20.f;
                            tf.weight = 500;
                            el::ui::TextProps tp{r_title.empty() ? r_url : r_title, el::Tk::kFontBase,
                                                 safe_url ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary};
                            tp.fontSpec = &tf;
                            tp.maxLines = 1;
                            tp.ellipsis = true;
                            el::ui::Text(tp, el::Mod().growWeight(1.f));
                          });
                      if (!r_snip.empty()) {
                        el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                        sf.size = 13.f;
                        sf.lineHeight = 19.f;
                        el::ui::TextProps sp{r_snip, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        sp.fontSpec = &sf;
                        sp.maxLines = 3;
                        sp.ellipsis = true;
                        el::ui::Text(sp, el::Mod().fillMaxWidth());
                      }
                      if (!r_date.empty()) {
                        el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                        df.size = 11.5f;
                        df.lineHeight = 16.f;
                        el::ui::TextProps dp{r_date, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                        dp.fontSpec = &df;
                        el::ui::Text(dp);
                      }
                    });
                  });
                }
              });
          return;
        }

        // 回退：WebFetch 内容或纯文本摘要
        std::wstring body_md = out_w;
        if (has_json && parsed.is_object() && parsed.contains("content") && parsed["content"].is_string()) {
          body_md = utf::utf8ToWide(parsed["content"].get<std::string>());
        }
        if (body_md.empty()) {
          el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
          nf.size = 12.f;
          el::ui::TextProps np{ctrl->tr(L"无返回内容", L"No content"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          np.fontSpec = &nf;
          el::ui::Text(np);
        } else {
          el::ui::Scroll(
              el::ui::ScrollProps{},
              el::Mod().fillMaxWidth().maxSize(10000.f, 260.f),
              [&]() {
                el::ui::MarkdownProps mp;
                mp.markdown = body_md;
                mp.fontSize = std::max(12.f, body_fs - 1.f);
                mp.selectable = true;
                mp.enableGfm = true;
                mp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
                el::ui::Markdown(mp, el::Mod().fillMaxWidth());
              });
        }
      });
  return true;
}

bool renderSearchToolBlock(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const std::wstring& out_w,
                           const DshPalette& pal) {
  if (item.tool_variant != ToolVariant::Search) return false;

  struct MatchLine {
    size_t line_no = 0;
    std::wstring text;
  };
  struct FileGroup {
    std::wstring path;
    std::vector<MatchLine> lines;
  };

  std::vector<FileGroup> groups;
  std::map<std::wstring, size_t> file_idx;
  size_t total_lines = 0;
  size_t meta_total = 0;
  bool meta_truncated = false;

  auto pushGroupLine = [&](const std::wstring& fpath, size_t ln, const std::wstring& snippet) {
    auto it = file_idx.find(fpath);
    size_t gi = 0;
    if (it == file_idx.end()) {
      gi = groups.size();
      file_idx[fpath] = gi;
      groups.push_back({fpath, {}});
    } else {
      gi = it->second;
    }
    if (ln > 0 || !snippet.empty()) {
      groups[gi].lines.push_back({ln, snippet});
    }
  };

  // 优先解析结构化 tool_meta_json（files / paths / matches / total / truncated）
  if (item.hasToolMeta()) {
    const nlohmann::json mj = item.parseToolMeta();
    meta_total = static_cast<size_t>(std::max(0, mj.value("total", mj.value("totalMatches", 0))));
    meta_truncated = mj.value("truncated", false);
    if (mj.contains("paths") && mj["paths"].is_array()) {
      for (const auto& pj : mj["paths"]) {
        if (pj.is_string()) {
          pushGroupLine(utf::utf8ToWide(pj.get<std::string>()), 0, {});
          ++total_lines;
        }
      }
    } else if (mj.contains("files") && mj["files"].is_array()) {
      for (const auto& fj : mj["files"]) {
        if (fj.is_string()) {
          pushGroupLine(utf::utf8ToWide(fj.get<std::string>()), 0, {});
          ++total_lines;
        } else if (fj.is_object()) {
          const std::wstring fp = utf::utf8ToWide(fj.value("path", fj.value("file", std::string{})));
          if (fp.empty()) continue;
          if (fj.contains("matches") && fj["matches"].is_array() && !fj["matches"].empty()) {
            for (const auto& m : fj["matches"]) {
              if (!m.is_object()) continue;
              const size_t ln = static_cast<size_t>(std::max(0, m.value("line", m.value("lineNumber", 0))));
              const std::wstring tx = utf::utf8ToWide(m.value("text", m.value("content", std::string{})));
              pushGroupLine(fp, ln, tx);
              ++total_lines;
            }
          } else {
            pushGroupLine(fp, 0, {});
            ++total_lines;
          }
        }
      }
    }
  }

  if (groups.empty()) {
    std::wistringstream iss(out_w);
    std::wstring raw_line;
    while (std::getline(iss, raw_line)) {
      if (!raw_line.empty() && raw_line.back() == L'\r') raw_line.pop_back();
      if (raw_line.empty()) continue;
      ++total_lines;

      // 识别 grep 样式 "path:line:content"（兼容 Windows 盘符 C:\...）
      const size_t search_start = (raw_line.size() > 2 && raw_line[1] == L':') ? 2u : 0u;
      const size_t c1 = raw_line.find(L':', search_start);
      const size_t c2 = (c1 != std::wstring::npos) ? raw_line.find(L':', c1 + 1) : std::wstring::npos;
      std::wstring fpath;
      size_t ln = 0;
      std::wstring snippet;
      if (c1 != std::wstring::npos && c2 != std::wstring::npos && c2 > c1 + 1) {
        bool digits = true;
        for (size_t k = c1 + 1; k < c2; ++k) {
          if (!std::iswdigit(raw_line[k])) { digits = false; break; }
        }
        if (digits) {
          fpath = raw_line.substr(0, c1);
          try { ln = static_cast<size_t>(std::stoull(raw_line.substr(c1 + 1, c2 - c1 - 1))); } catch (...) { ln = 0; }
          snippet = raw_line.substr(c2 + 1);
        }
      }
      if (fpath.empty()) fpath = raw_line;
      pushGroupLine(fpath, ln, snippet);
    }
  }

  auto show_all = el::ui::UseState(false);
  const bool expanded_all = show_all.get();
  constexpr size_t kHeadCap = 8;
  constexpr size_t kTailCap = 8;
  const size_t line_cap = kHeadCap + kTailCap;

  const float code_fs = static_cast<float>(ctrl->codeFontSizePx());
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_l1, 0.5f)
          .radius(16.f)
          .clipContent(),
      [&]() {
        // 汇总顶栏（对齐原版 SearchBlock：区分 glob 路径计数与 grep 匹配计数，13px/20px 二级灰）
        auto collapsed_files = el::ui::UseState(std::unordered_set<size_t>{});
        const bool is_glob = (item.tool_name == L"glob" || item.tool_name == L"find_by_name" ||
                              item.tool_name == L"list_dir");
        el::ui::Row(el::Mod().fillMaxWidth().padding(14.f, 9.f).gapSize(12.f).alignItems(el::Align::Center), [&]() {
          const size_t disp_total = std::max(total_lines, meta_total);
          std::wstring hdr;
          if (is_glob) {
            hdr = ctrl->isEnglish()
                      ? (std::to_wstring(groups.size()) + L" files")
                      : (L"找到 " + std::to_wstring(groups.size()) + L" 个文件");
          } else if (meta_truncated && disp_total > total_lines) {
            hdr = ctrl->isEnglish()
                      ? (L"Showing " + std::to_wstring(total_lines) + L" of " + std::to_wstring(disp_total) +
                         L" matches · " + std::to_wstring(groups.size()) + L" files")
                      : (L"显示 " + std::to_wstring(total_lines) + L" / " + std::to_wstring(disp_total) +
                         L" 条匹配 · " + std::to_wstring(groups.size()) + L" 个文件");
          } else {
            hdr = ctrl->isEnglish()
                      ? (std::to_wstring(disp_total) + L" matches · " + std::to_wstring(groups.size()) + L" files")
                      : (L"匹配 " + std::to_wstring(disp_total) + L" 条 · 共 " + std::to_wstring(groups.size()) + L" 个文件");
          }
          if (meta_truncated && disp_total == total_lines) {
            hdr += ctrl->isEnglish() ? L" (truncated)" : L"（已截断）";
          }
          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
          hf.size = 13.f;
          hf.weight = 400;
          hf.lineHeight = 20.f;
          el::ui::TextProps hp{hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          hp.fontSpec = &hf;
          el::ui::Text(hp, el::Mod().growWeight(1.f));

          renderCopyWithFeedbackBtn(ctrl, pal, out_w, ctrl->tr(L"复制搜索结果", L"Copy results"));
        });

        if (groups.empty()) {
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
          el::ui::Box(el::Mod().fillMaxWidth().padding(14.f, 12.f), [&]() {
            el::FontSpec ef = el::Tok::font(el::Tk::kFontMono);
            ef.size = code_fs;
            ef.lineHeight = 22.f;
            el::ui::TextProps ep{ctrl->tr(L"未找到匹配项", L"No matches"), el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
            ep.fontSpec = &ef;
            el::ui::Text(ep);
          });
          return;
        }

        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
        el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 8.f, 0.f, 12.f), [&]() {
          size_t rendered_rows = 0;
          size_t hidden_rows = 0;

          for (size_t gi = 0; gi < groups.size(); ++gi) {
            const auto& g = groups[gi];
            const bool file_collapsed = !g.lines.empty() && collapsed_files.get().contains(gi);
            const size_t group_cost = file_collapsed ? 1u : std::max<size_t>(1, g.lines.size());
            if (!expanded_all && rendered_rows >= line_cap) {
              hidden_rows += group_cost;
              continue;
            }
            // 每组文件独立 Key 隔离，避免折叠首个文件导致后续文件行 renderSpringChevron 弹簧态重建跳变
            el::ui::Key(0x535243480000ULL ^ static_cast<uint64_t>(gi + 1), [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fillMaxWidth().fixedHeight(22.f).padding(14.f, 0.f).gapSize(6.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 0.f, el::Color(0u), 0.f,
                el::ui::makeClickHandler([ctrl, fp = g.path, ln = g.lines.empty() ? size_t{0} : g.lines.front().line_no]() {
                  ctrl->openWorkspaceFileInDock(fp, ln);
                }),
                [&]() {
                  if (!g.lines.empty()) {
                    el::ui::Box(
                        el::Mod().fixedWidth(16.f).fixedHeight(16.f).alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                        el::ui::makeClickHandler([collapsed_files, gi]() mutable {
                          auto next = collapsed_files.peek();
                          if (next.contains(gi)) next.erase(gi);
                          else next.insert(gi);
                          collapsed_files.set(std::move(next));
                        }),
                        [&]() { renderSpringChevron(!file_collapsed, 10.f, pal.text_tertiary, true); });
                  }
                  el::FontSpec ff = el::Tok::font(el::Tk::kFontMono);
                  ff.size = code_fs;
                  ff.weight = 600;
                  ff.lineHeight = 22.f;
                  el::ui::TextProps fp{g.path, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                  fp.fontSpec = &ff;
                  fp.maxLines = 1;
                  fp.ellipsis = true;
                  el::ui::Text(fp, el::Mod().growWeight(1.f));
                  if (!g.lines.empty()) {
                    el::FontSpec cf = el::Tok::font(el::Tk::kFontMono);
                    cf.size = code_fs;
                    cf.weight = 400;
                    cf.lineHeight = 22.f;
                    const std::wstring cnt_w = std::to_wstring(g.lines.size());
                    el::ui::TextProps cp{cnt_w, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                    cp.fontSpec = &cf;
                    el::ui::Text(cp);
                  }
                });

            if (g.lines.empty() || file_collapsed) {
              ++rendered_rows;
              return;
            }
            for (size_t mi = 0; mi < g.lines.size(); ++mi) {
              const auto& ml = g.lines[mi];
              if (!expanded_all && rendered_rows >= line_cap) {
                ++hidden_rows;
                continue;
              }
              ++rendered_rows;
              el::ui::Key(0x53524C4E0000ULL ^ (static_cast<uint64_t>(gi + 1) << 16) ^ static_cast<uint64_t>(mi + 1), [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().fixedHeight(22.f).padding(14.f, 0.f).gapSize(8.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 0.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([ctrl, fp = g.path, ln = ml.line_no]() {
                      ctrl->openWorkspaceFileInDock(fp, ln);
                    }),
                    [&]() {
                      if (ml.line_no > 0) {
                        el::FontSpec lf = el::Tok::font(el::Tk::kFontMono);
                        lf.size = code_fs;
                        lf.lineHeight = 22.f;
                        const std::wstring line_w = std::to_wstring(ml.line_no);
                        el::ui::TextProps lp{line_w, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                        lp.fontSpec = &lf;
                        el::ui::Text(lp, el::Mod().minSize(28.f, 0.f));
                      }
                      el::FontSpec sf = el::Tok::font(el::Tk::kFontMono);
                      sf.size = code_fs;
                      sf.lineHeight = 22.f;
                      el::ui::TextProps sp{ml.text, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                      sp.fontSpec = &sf;
                      sp.maxLines = 1;
                      sp.ellipsis = true;
                      el::ui::Text(sp, el::Mod().growWeight(1.f));
                    });
              });
            }
            });
          }

          if (hidden_rows > 0 || (expanded_all && total_lines > line_cap)) {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fillMaxWidth().fixedHeight(22.f).padding(14.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 0.f, el::Color(0u), 0.f,
                el::ui::makeClickHandler([show_all]() mutable { show_all.set(!show_all.peek()); }),
                [&]() {
                  const std::wstring lbl =
                      expanded_all
                          ? std::wstring(ctrl->tr(L"收起结果", L"Collapse results"))
                          : (ctrl->isEnglish()
                                 ? (L"Show " + std::to_wstring(hidden_rows) + L" more lines")
                                 : (L"展开其余 " + std::to_wstring(hidden_rows) + L" 行"));
                  el::FontSpec tf = el::Tok::font(el::Tk::kFontMono);
                  tf.size = code_fs;
                  tf.weight = 400;
                  tf.lineHeight = 22.f;
                  el::ui::TextProps tp{lbl, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                  tp.fontSpec = &tf;
                  el::ui::Text(tp);
                });
          }
        });
      });
  return true;
}

void renderTodoDiffBlock(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const DshPalette& pal) {
  auto show_unchanged = el::ui::UseState(false);

  // 回溯紧邻的前一次 todo_write 快照（保留原始顺序、支持空列表重置与 PTC 内嵌 todo_write）
  std::vector<TodoItemView> prev_order;
  std::unordered_map<std::wstring, std::wstring> prev_map;
  bool has_prev = false;
  auto applyPrevList = [&](const std::vector<TodoItemView>& list) {
    prev_order = list;
    prev_map.clear();
    for (const auto& pt : list) prev_map[pt.content] = pt.status;
    has_prev = true;
  };
  for (const auto& it : ctrl->activeItems()) {
    if (it.stable_id == item.stable_id) break;
    if (it.kind != ChatDisplayItem::Kind::ToolCall) continue;
    if (it.tool_name == L"todo_write" || it.tool_name == L"update_todos" || !it.tool_todos.empty()) {
      applyPrevList(it.tool_todos);
    } else if (!it.sub_calls.empty()) {
      for (const auto& sc : it.sub_calls) {
        if (sc.name != L"todo_write" && sc.name != L"update_todos") continue;
        if (sc.args_utf8.empty() || sc.args_utf8.front() != '{') continue;
        try {
          const auto aj = nlohmann::json::parse(sc.args_utf8);
          if (aj.is_object() && aj.contains("todos") && aj["todos"].is_array()) {
            std::vector<TodoItemView> parsed_todos;
            for (const auto& tj : aj["todos"]) {
              if (!tj.is_object()) continue;
              const std::string c = tj.value("content", std::string{});
              if (c.empty()) continue;
              parsed_todos.push_back({utf::utf8ToWide(c), utf::utf8ToWide(tj.value("status", std::string{"pending"}))});
            }
            applyPrevList(parsed_todos);
          }
        } catch (...) {}
      }
    }
  }

  struct TodoDiffEntry {
    enum class Kind : uint8_t { Added, Changed, Removed, Unchanged };
    Kind kind = Kind::Unchanged;
    std::wstring content;
    std::wstring prev_status;
    std::wstring cur_status;
  };
  std::vector<TodoDiffEntry> changed_list;
  std::vector<TodoDiffEntry> unchanged_list;
  std::unordered_set<std::wstring> seen_cur;

  int done_cnt = 0;
  std::wstring active_task;
  for (const auto& td : item.tool_todos) {
    seen_cur.insert(td.content);
    if (td.status == L"completed" || td.status == L"done") ++done_cnt;
    else if (td.status == L"in_progress" && active_task.empty()) active_task = td.content;

    if (!has_prev) {
      changed_list.push_back({TodoDiffEntry::Kind::Added, td.content, {}, td.status});
    } else {
      auto pit = prev_map.find(td.content);
      if (pit == prev_map.end()) {
        changed_list.push_back({TodoDiffEntry::Kind::Added, td.content, {}, td.status});
      } else if (pit->second != td.status) {
        changed_list.push_back({TodoDiffEntry::Kind::Changed, td.content, pit->second, td.status});
      } else {
        unchanged_list.push_back({TodoDiffEntry::Kind::Unchanged, td.content, pit->second, td.status});
      }
    }
  }
  if (has_prev) {
    for (const auto& pt : prev_order) {
      if (!seen_cur.contains(pt.content)) {
        changed_list.push_back({TodoDiffEntry::Kind::Removed, pt.content, pt.status, {}});
      }
    }
  }

  std::wstring hdr = std::to_wstring(done_cnt) + L"/" + std::to_wstring(item.tool_todos.size());
  if (!active_task.empty()) hdr += L" · " + active_task;

  auto statusText = [&](const std::wstring& s) -> std::wstring_view {
    if (s == L"completed" || s == L"done") return ctrl->tr(L"完成", L"done");
    if (s == L"in_progress") return ctrl->tr(L"进行中", L"active");
    return ctrl->tr(L"待办", L"todo");
  };

  auto renderEntry = [&](const TodoDiffEntry& e) {
    const bool removed = (e.kind == TodoDiffEntry::Kind::Removed);
    const bool done = !removed && (e.cur_status == L"completed" || e.cur_status == L"done");
    const bool active = !removed && (e.cur_status == L"in_progress");
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
      if (e.kind == TodoDiffEntry::Kind::Added && has_prev) {
        el::FontSpec pf = el::Tok::font(el::Tk::kFontMono);
        pf.size = 12.f;
        pf.weight = 600;
        el::ui::TextProps pp{L"+", el::Tk::kFontMono, el::Tk::kColorSuccess};
        pp.fontSpec = &pf;
        el::ui::Text(pp, el::Mod().fixedWidth(14.f));
      } else if (removed) {
        el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
        mf.size = 12.f;
        mf.weight = 600;
        el::ui::TextProps mp{L"−", el::Tk::kFontMono, el::Tk::kColorDanger};
        mp.fontSpec = &mf;
        el::ui::Text(mp, el::Mod().fixedWidth(14.f));
      } else {
        // 对齐原版 TodoDiff：完成用对勾、进行中用三角、待办用空心方框
        el::ui::Box(
            el::Mod().fixedWidth(14.f).fixedHeight(14.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
            [&]() {
              if (done) {
                renderDshIcon(DshIcon::CheckMark, 12.f, pal.success);
              } else if (active) {
                renderDshIcon(DshIcon::TriangleRight, 10.f, pal.accent);
              } else {
                el::ui::Box(el::Mod().fixedWidth(10.f).fixedHeight(10.f).radius(2.5f).border(pal.text_muted, 1.f));
              }
            });
      }

      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
      tf.size = 12.5f;
      tf.weight = active ? 500 : 400;
      el::ui::TextProps tp{e.content, el::Tk::kFontBase,
                           (done || removed) ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary};
      tp.fontSpec = &tf;
      tp.strikethrough = removed;
      el::ui::Text(tp, el::Mod().growWeight(1.f));

      el::FontSpec stf = el::Tok::font(el::Tk::kFontMono);
      stf.size = 10.5f;
      std::wstring st_lbl;
      if (e.kind == TodoDiffEntry::Kind::Changed) {
        st_lbl = std::wstring(statusText(e.prev_status)) + L" → " + std::wstring(statusText(e.cur_status));
      } else if (removed) {
        st_lbl = std::wstring(ctrl->tr(L"已移除", L"removed"));
      } else {
        st_lbl = std::wstring(statusText(e.cur_status));
      }
      el::ui::TextProps stp{st_lbl, el::Tk::kFontMono,
                            removed ? el::Tk::kColorDanger
                                    : (done ? el::Tk::kColorSuccess
                                            : (active ? el::Tk::kColorPrimary : el::Tk::kColorTextDisabled))};
      stp.fontSpec = &stf;
      el::ui::Text(stp);
    });
  };

  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_l1, 0.5f)
          .radius(16.f)
          .padding(14.f, 9.f)
          .gapSize(6.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
          renderDshIcon(DshIcon::CheckMark, 13.f, pal.accent);
          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
          hf.size = 12.f;
          hf.weight = 600;
          el::ui::TextProps hp{hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          hp.fontSpec = &hf;
          hp.maxLines = 1;
          hp.ellipsis = true;
          el::ui::Text(hp, el::Mod().growWeight(1.f));
        });

        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

        // 检测是否仅重排顺序或列表完全无变更
        bool reordered_only = false;
        if (changed_list.empty() && has_prev && prev_order.size() == item.tool_todos.size()) {
          for (size_t ti = 0; ti < prev_order.size(); ++ti) {
            if (prev_order[ti].content != item.tool_todos[ti].content) {
              reordered_only = true;
              break;
            }
          }
        }
        if (changed_list.empty()) {
          el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
          nf.size = 12.f;
          el::ui::TextProps np{
              reordered_only ? ctrl->tr(L"仅调整了待办顺序", L"Reordered items")
                             : ctrl->tr(L"列表无变更", L"No changes to the list"),
              el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          np.fontSpec = &nf;
          el::ui::Text(np);
        } else {
          for (const auto& e : changed_list) renderEntry(e);
        }

        if (!unchanged_list.empty()) {
          const std::wstring unc_lbl =
              ctrl->isEnglish()
                  ? (L"Unchanged (" + std::to_wstring(unchanged_list.size()) + L")")
                  : (L"未变更（" + std::to_wstring(unchanged_list.size()) + L"）");
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(22.f).padding(4.f, 0.f).gapSize(4.f)
                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
              el::ui::makeActivatableHandler([show_unchanged]() mutable {
                show_unchanged.set(!show_unchanged.peek());
              }),
              [&]() {
                renderSpringChevron(show_unchanged.get(), 11.f, pal.text_tertiary, true);
                el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                uf.size = 11.5f;
                el::ui::TextProps up{unc_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                up.fontSpec = &uf;
                el::ui::Text(up);
              },
              pal.bg_active, true);

          renderAnimatedDisclosure(show_unchanged.get(), [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f).padding(0.f, 2.f, 0.f, 0.f), [&]() {
              for (const auto& e : unchanged_list) renderEntry(e);
            });
          });
        }
      });
}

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

void renderPlanApprovalCard(const std::shared_ptr<AppController>& ctrl,
                            const nlohmann::json& pr,
                            const DshPalette& pal,
                            float body_fs) {
  const std::wstring plan_title = utf::utf8ToWide(pr.value("title", std::string{"Implementation Plan"}));
  const std::wstring plan_md = utf::utf8ToWide(pr.value("plan", std::string{}));
  const std::string status = pr.value("decision", pr.value("status", std::string{}));
  const std::wstring feedback = utf::utf8ToWide(pr.value("feedback", std::string{}));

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

void renderIoCardBlock(const std::shared_ptr<AppController>& ctrl,
                       const std::wstring& args_w,
                       const std::wstring& out_w,
                       bool is_error,
                       bool tool_done,
                       const DshPalette& pal) {
  if (args_w.empty() && out_w.empty() && !tool_done) return;
  const float code_fs = static_cast<float>(ctrl->codeFontSizePx());
  const float io_lh = 16.f + (code_fs - 11.f);

  // 通用/MCP 工具参数若是紧凑单行 JSON，格式化为 2 空格缩进提高可读性
  std::wstring pretty_args = args_w;
  if (args_w.size() >= 2 && (args_w.front() == L'{' || args_w.front() == L'[') &&
      args_w.find(L'\n') == std::wstring::npos && args_w.size() <= 16384) {
    try {
      const auto pj = nlohmann::json::parse(utf::wideToUtf8(args_w));
      pretty_args = utf::utf8ToWide(pj.dump(2));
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

bool renderSplitIoToolBlock(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const std::wstring& args_w,
                            const std::wstring& out_w,
                            const DshPalette& pal,
                            bool scope_hovered,
                            std::function<void()> on_inspect) {
  // 对齐原版 ToolDetails：对结构化 JSON 参数工具渲染紧凑键值摘要表，替代冗长原始 JSON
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
    renderIoCardBlock(ctrl, args_w, out_w, item.is_error, item.tool_done, pal);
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
          // 对齐原版 ToolDetails：13px/20px 正文字体，caption 弱灰键 + secondary 值；含 Inspect 时右留 88px 避让胶囊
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

          if (!out_w.empty() || item.tool_done) {
            el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
            renderIoSectionRow(ctrl, ctrl->tr(L"输出", L"OUT"), out_w, item.is_error, true, pal, code_fs, io_lh);
          }
        });

    // 对齐原版 ToolRow .detailsInspect：卡片右上角 12px 悬停显现 Inspect 胶囊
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
