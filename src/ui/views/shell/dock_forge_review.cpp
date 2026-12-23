#include "ui/views/shell/dock_forge_review.h"

#include "base/utf.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cwctype>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::string formatBlockquoteBody(std::string_view body) {
  std::string out;
  out.reserve(body.size() + 16);
  for (size_t i = 0; i < body.size(); ++i) {
    if (body[i] == '\r') continue;
    out.push_back(body[i]);
    if (body[i] == '\n') out += "> ";
  }
  return out;
}

std::weak_ptr<AppController> tryWeakController(IUiHostBridge& bridge) {
  if (auto* ac = dynamic_cast<AppController*>(&bridge)) {
    return ac->weak_from_this();
  }
  return {};
}

bool isBlankWString(std::wstring_view s) noexcept {
  for (wchar_t c : s) {
    if (!std::iswspace(c)) return false;
  }
  return true;
}

// 从完整 Unified Diff 中提取指定文件路径对应的 diff --git 片段
std::string_view extractFileUnifiedDiff(std::string_view full_diff, std::string_view target_path) {
  if (full_diff.empty() || target_path.empty()) return full_diff;
  std::string norm_target(target_path);
  std::replace(norm_target.begin(), norm_target.end(), '\\', '/');

  const std::string needle_b = " b/" + norm_target;
  const std::string needle_a = " a/" + norm_target + " ";
  const std::string needle_plus = "+++ b/" + norm_target;

  size_t pos = 0;
  while (pos < full_diff.size()) {
    size_t hdr = full_diff.find("diff --git ", pos);
    if (hdr == std::string_view::npos) break;
    size_t next_hdr = full_diff.find("\ndiff --git ", hdr + 11);
    const size_t seg_end = (next_hdr == std::string_view::npos) ? full_diff.size() : (next_hdr + 1);
    const std::string_view seg = full_diff.substr(hdr, seg_end - hdr);
    const size_t first_nl = seg.find('\n');
    const std::string_view first_line = (first_nl == std::string_view::npos) ? seg : seg.substr(0, first_nl);

    bool matched = false;
    if (first_line.ends_with(needle_b) || first_line.find(needle_a) != std::string_view::npos) {
      matched = true;
    } else if (seg.find(needle_plus) != std::string_view::npos) {
      matched = true;
    }
    if (matched) return seg;
    if (next_hdr == std::string_view::npos) break;
    pos = next_hdr + 1;
  }
  return {};
}

std::string normalizeDiffPath(std::string_view p) {
  std::string out(p);
  std::replace(out.begin(), out.end(), '\\', '/');
  if (out.starts_with("b/") || out.starts_with("a/")) out.erase(0, 2);
  return out;
}

// 解析 unified diff hunk 头 `@@ -a,b +c,d @@` 中的新文件起始行号 c
int parseHunkNewStart(std::string_view line) noexcept {
  const size_t plus = line.find('+');
  if (plus == std::string_view::npos || plus + 1 >= line.size()) return 0;
  int val = 0;
  size_t i = plus + 1;
  while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) {
    val = val * 10 + (line[i] - '0');
    ++i;
  }
  return val;
}

// 解析可供远端线程回复的目标 ID（GitHub 需数字 review comment ID，GitLab 需 discussion_id）
std::string resolveReplyTargetId(const plugin::ForgeReviewCommentItem& cm, std::string_view forge_kind) {
  const std::string& cand = !cm.reply_to_id.empty() ? cm.reply_to_id : cm.id;
  if (cand.empty()) return {};
  if (forge_kind == "gitlab") return cm.reply_to_id.empty() ? std::string{} : cm.reply_to_id;
  const bool numeric = std::all_of(cand.begin(), cand.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
  return numeric ? cand : std::string{};
}

// 渲染带「回复」输入提交条的评审评论卡片（同时复用于 Diff 行内讨论与线程回复区）
void renderReviewCommentReplyCard(const std::shared_ptr<plugin::ForgeService>& svc,
                                  const std::string& ws,
                                  const std::weak_ptr<AppController>& weak_ctrl,
                                  const plugin::ForgePrView& snap,
                                  const plugin::ForgeReviewCommentItem& cm,
                                  const std::string& card_key,
                                  el::State<std::string> active_reply_key,
                                  el::State<std::wstring> reply_draft,
                                  bool en,
                                  const DshPalette& pal,
                                  bool inline_style) {
  const std::string reply_id = resolveReplyTargetId(cm, snap.forge_kind);
  const bool can_reply = (snap.state == "OPEN" && !reply_id.empty());
  const bool replying = can_reply && (active_reply_key.get() == card_key);

  el::ui::Column(
      el::Mod().fillMaxWidth()
          .background(inline_style ? pal.bg_subtle : pal.bg_surface)
          .border(pal.border_card, inline_style ? 0.5f : 1.f)
          .radius(8.f).padding(10.f, 8.f).gapSize(6.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
          std::string loc = cm.author.empty() ? "reviewer" : ("@" + cm.author);
          if (!inline_style && !cm.path.empty()) {
            loc += " · " + cm.path + (cm.line > 0 ? (":" + std::to_string(cm.line)) : "");
          }
          const std::wstring loc_w = utf::utf8ToWide(loc);
          el::FontSpec af = el::Tok::font(el::Tk::kFontMono);
          af.size = 11.f;
          af.weight = 600;
          el::ui::TextProps ap{loc_w, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
          ap.fontSpec = &af;
          ap.maxLines = 1;
          ap.ellipsis = true;
          el::ui::Text(ap, el::Mod().growWeight(1.f));

          if (cm.resolved) {
            el::ui::TagProps rt;
            rt.text = en ? L"Resolved" : L"已解决";
            rt.type = 1;
            rt.size = el::ControlSize::Sm;
            rt.effect = el::ui::TagEffect::Light;
            rt.round = true;
            el::ui::Tag(rt);
          }

          if (can_reply) {
            renderSecondaryOutlineBtn(
                pal, replying ? (en ? L"Cancel" : L"取消") : (en ? L"Reply" : L"回复"),
                true, snap.action_busy,
                [active_reply_key, reply_draft, card_key, replying]() mutable {
                  active_reply_key.set(replying ? std::string{} : card_key);
                  reply_draft.set(L"");
                });
          }

          if (!cm.thread_id.empty()) {
            renderSecondaryOutlineBtn(
                pal, cm.resolved ? (en ? L"Unresolve" : L"取消解决") : (en ? L"Resolve" : L"解决"),
                true, snap.action_busy,
                [svc, ws, weak_ctrl, tid = cm.thread_id, next_resolved = !cm.resolved]() {
                  std::string err;
                  if (svc->resolveThread(ws, tid, next_resolved, &err)) {
                    if (auto c = weak_ctrl.lock()) {
                      c->showToast(next_resolved ? (c->isEnglish() ? L"Resolving thread…" : L"正在标记为已解决…")
                                                 : (c->isEnglish() ? L"Reopening thread…" : L"正在取消解决…"),
                                   false);
                    }
                  } else if (!err.empty()) {
                    if (auto c = weak_ctrl.lock()) c->showBanner(utf::utf8ToWide(err));
                  }
                });
          }

          renderSecondaryOutlineBtn(
              pal, en ? L"Send to AI" : L"发给 AI 修改", true, false,
              [weak_ctrl, cm]() {
                if (auto app = weak_ctrl.lock()) {
                  const bool is_en = app->isEnglish();
                  std::string quote = is_en ? "> Review comment" : "> 评审意见";
                  if (!cm.author.empty()) quote += " (@" + cm.author + ")";
                  if (!cm.path.empty()) {
                    quote += (is_en ? " on `" : " 位于 `") + cm.path +
                             (cm.line > 0 ? (":" + std::to_string(cm.line)) : "") + "`";
                  }
                  quote += (is_en ? ":\n> " : "：\n> ") + formatBlockquoteBody(cm.body) +
                           (is_en ? "\n\nPlease address this review comment.\n"
                                  : "\n\n请根据上述评审意见修改代码。\n");
                  app->appendComposerDraft(utf::utf8ToWide(quote));
                }
              });
        });

        const std::wstring body_w = utf::utf8ToWide(cm.body);
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = 12.f;
        el::ui::TextProps bp{body_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        bp.fontSpec = &bf;
        bp.selectable = true;
        bp.wrap = true;
        el::ui::Text(bp, el::Mod().fillMaxWidth());

        if (replying) {
          auto submitReply = [svc, ws, weak_ctrl, reply_id, active_reply_key, reply_draft]() mutable {
            const std::wstring raw = reply_draft.peek();
            if (isBlankWString(raw)) return;
            std::string err;
            if (svc->replyComment(ws, reply_id, utf::wideToUtf8(raw), &err)) {
              reply_draft.set(L"");
              active_reply_key.set({});
              if (auto c = weak_ctrl.lock()) {
                c->showToast(c->isEnglish() ? L"Posting reply…" : L"正在发送回复…", false);
              }
            } else if (!err.empty()) {
              if (auto c = weak_ctrl.lock()) c->showBanner(utf::utf8ToWide(err));
            }
          };
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            el::ui::InputProps rin;
            rin.value = reply_draft.get();
            rin.placeholder = en ? L"Write a reply…" : L"输入回复内容…";
            rin.size = el::ControlSize::Sm;
            rin.onChange = [reply_draft](std::wstring v) mutable { reply_draft.set(std::move(v)); };
            rin.onSubmit = submitReply;
            el::ui::Input(rin, el::Mod().growWeight(1.f));

            renderPrimaryActionBtn(
                pal, en ? L"Send" : L"发送",
                snap.action_busy || isBlankWString(reply_draft.get()),
                submitReply);
          });
        }
      });
}

// 渲染带 +/-/@@ 语法高亮、目标行号评论与行内讨论回复的远程 Unified Diff 滚动视窗
void renderRemoteUnifiedDiffBox(const std::shared_ptr<plugin::ForgeService>& svc,
                                const std::string& ws,
                                const std::weak_ptr<AppController>& weak_ctrl,
                                const plugin::ForgePrView& snap,
                                const std::string& selected_file,
                                bool en,
                                const DshPalette& pal,
                                std::function<void()> on_show_all) {
  constexpr size_t kMaxRenderedLines = 800;
  auto active_line_key = el::ui::UseState(std::string{});
  auto line_draft = el::ui::UseState(std::wstring{});
  auto active_reply_key = el::ui::UseState(std::string{});
  auto reply_draft = el::ui::UseState(std::wstring{});
  const std::string cur_pr_key = ws + "#" + std::to_string(snap.number);
  auto diff_pr_key = el::ui::UseState(cur_pr_key);
  if (diff_pr_key.peek() != cur_pr_key) {
    diff_pr_key.mutate() = cur_pr_key;
    active_line_key.mutate().clear();
    line_draft.mutate().clear();
    active_reply_key.mutate().clear();
    reply_draft.mutate().clear();
  }

  const std::string_view diff_slice =
      selected_file.empty() ? std::string_view(snap.unified_diff)
                            : extractFileUnifiedDiff(snap.unified_diff, selected_file);

  // 预索引行级评审评论，按规范化 `path:line` 挂载到对应 Diff 行下方
  std::unordered_map<std::string, std::vector<const plugin::ForgeReviewCommentItem*>> comments_by_line;
  for (const auto& cm : snap.comments) {
    if (!cm.path.empty() && cm.line > 0) {
      comments_by_line[normalizeDiffPath(cm.path) + ":" + std::to_string(cm.line)].push_back(&cm);
    }
  }

  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f)
          .radius(10.f).clipContent(),
      [&]() {
        // Diff 头部条
        el::ui::Row(
            el::Mod().fillMaxWidth().background(pal.bg_subtle).padding(10.f, 6.f)
                .gapSize(8.f).alignItems(el::Align::Center),
            [&]() {
              const std::wstring title_w =
                  selected_file.empty()
                      ? std::wstring(en ? L"Remote Unified Diff" : L"远程 Unified Diff")
                      : (L"Diff · " + utf::utf8ToWide(selected_file));
              el::FontSpec tf = el::Tok::font(el::Tk::kFontMono);
              tf.size = 11.5f;
              tf.weight = 600;
              el::ui::TextProps tp{title_w, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
              tp.fontSpec = &tf;
              tp.maxLines = 1;
              tp.ellipsis = true;
              el::ui::Text(tp, el::Mod().growWeight(1.f));

              if (!selected_file.empty() && on_show_all) {
                renderSecondaryOutlineBtn(pal, en ? L"All Files" : L"查看全部", true, false, std::move(on_show_all));
              }
            });
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

        if (snap.diff_loading) {
          el::ui::Box(el::Mod().fillMaxWidth().padding(14.f), [&]() {
            el::ui::TextProps lp{en ? L"Fetching remote unified diff…" : L"正在拉取远程 Unified Diff…",
                                 el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            el::ui::Text(lp);
          });
          return;
        }
        if (!snap.diff_error.empty()) {
          el::ui::Box(el::Mod().fillMaxWidth().padding(12.f), [&]() {
            const std::wstring err_w = utf::utf8ToWide(snap.diff_error);
            el::ui::TextProps ep{err_w, el::Tk::kFontBase, el::Tk::kColorDanger};
            ep.selectable = true;
            el::ui::Text(ep, el::Mod().fillMaxWidth());
          });
          return;
        }
        if (diff_slice.empty()) {
          el::ui::Box(el::Mod().fillMaxWidth().padding(14.f), [&]() {
            const std::wstring empty_w =
                selected_file.empty()
                    ? std::wstring(en ? L"No diff content returned." : L"暂无远程 Diff 内容")
                    : std::wstring(en ? L"No diff hunk matched this file (may be binary or truncated)."
                                      : L"未匹配到该文件的 Diff 片段（可能为二进制文件或已截断）");
            el::ui::TextProps ep{empty_w, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            el::ui::Text(ep);
          });
          return;
        }

        renderBoundedScrollContainer(
            360.f, true, pal.bg_surface, 14.f, 2.f, 0.f,
            [&]() {
              el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
              mf.size = 11.5f;
              el::FontSpec hf = mf;
              hf.weight = 600;
              el::FontSpec nf = mf;
              nf.size = 10.5f;

              std::string cur_file = normalizeDiffPath(selected_file);
              int new_line = 0;
              bool in_hunk = false;

              size_t pos = 0;
              size_t rendered = 0;
              bool truncated = false;
              while (pos < diff_slice.size()) {
                if (rendered >= kMaxRenderedLines) {
                  truncated = true;
                  break;
                }
                const size_t nl = diff_slice.find('\n', pos);
                std::string_view line =
                    (nl == std::string_view::npos) ? diff_slice.substr(pos) : diff_slice.substr(pos, nl - pos);
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

                el::Color row_bg(0u);
                el::Color marker(0u);
                el::TokenId fg_tok = el::Tk::kColorTextPrimary;
                const el::FontSpec* font_ptr = &mf;
                int row_line_no = 0;

                if (line.starts_with("@@")) {
                  row_bg = pal.accent_soft;
                  marker = pal.accent;
                  fg_tok = el::Tk::kColorPrimary;
                  font_ptr = &hf;
                  new_line = parseHunkNewStart(line);
                  in_hunk = (new_line > 0);
                } else if (line.starts_with("diff --git ")) {
                  row_bg = pal.bg_subtle;
                  fg_tok = el::Tk::kColorTextSecondary;
                  font_ptr = &hf;
                  in_hunk = false;
                  new_line = 0;
                  if (const size_t bp = line.rfind(" b/"); bp != std::string_view::npos) {
                    cur_file = normalizeDiffPath(line.substr(bp + 3));
                  }
                } else if (line.starts_with("+++ ")) {
                  row_bg = pal.bg_subtle;
                  fg_tok = el::Tk::kColorTextSecondary;
                  font_ptr = &hf;
                  if (line.starts_with("+++ b/")) cur_file = normalizeDiffPath(line.substr(6));
                  else if (line == "+++ /dev/null") cur_file.clear();
                } else if (line.starts_with("index ") || line.starts_with("--- ")) {
                  row_bg = pal.bg_subtle;
                  fg_tok = el::Tk::kColorTextSecondary;
                  font_ptr = &hf;
                } else if (!line.empty() && line[0] == '+') {
                  row_bg = pal.file_diff_add_bg;
                  marker = pal.file_diff_add_marker;
                  fg_tok = el::Tk::kColorSuccess;
                  if (in_hunk && new_line > 0) row_line_no = new_line++;
                } else if (!line.empty() && line[0] == '-') {
                  row_bg = pal.file_diff_del_bg;
                  marker = pal.file_diff_del_marker;
                  fg_tok = el::Tk::kColorDanger;
                } else if (in_hunk && new_line > 0 && (line.empty() || line[0] == ' ')) {
                  row_line_no = new_line++;
                }

                const bool can_comment = (snap.state == "OPEN" && !cur_file.empty() && row_line_no > 0);
                const std::string row_key =
                    (!cur_file.empty() && row_line_no > 0) ? (cur_file + ":" + std::to_string(row_line_no)) : std::string{};
                const bool editor_open = can_comment && (active_line_key.get() == row_key);

                el::ui::Row(
                    el::Mod().fillMaxWidth().alignItems(el::Align::Stretch).background(row_bg),
                    [&]() {
                      el::ui::Box(el::Mod().fixedWidth(3.f).background(marker));

                      const std::wstring ln_w = row_line_no > 0 ? std::to_wstring(row_line_no) : std::wstring{};
                      el::ui::TextProps np{ln_w, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                      np.fontSpec = &nf;
                      el::ui::Text(np, el::Mod().fixedWidth(38.f).padding(4.f, 1.5f));

                      const std::wstring wline = line.empty() ? std::wstring(L" ") : utf::utf8ToWide(line);
                      el::ui::TextProps lp{wline, el::Tk::kFontMono, fg_tok};
                      lp.fontSpec = font_ptr;
                      lp.wrap = true;
                      lp.selectable = true;
                      el::ui::Text(lp, el::Mod().growWeight(1.f).padding(4.f, 1.5f));

                      if (can_comment) {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod().fixedHeight(20.f).padding(6.f, 0.f).margin(2.f)
                                .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                            editor_open ? pal.accent_soft : pal.bg_subtle, pal.bg_hover, 5.f,
                            editor_open ? pal.accent.withAlpha(0.5f) : pal.border_hairline, 0.5f,
                            el::ui::makeClickHandler([active_line_key, line_draft, row_key, editor_open]() mutable {
                              if (editor_open) {
                                active_line_key.set({});
                                line_draft.set(L"");
                              } else {
                                active_line_key.set(row_key);
                                line_draft.set(L"");
                              }
                            }),
                            [&]() {
                              el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                              bf.size = 10.5f;
                              bf.weight = 500;
                              el::ui::TextProps bp{en ? L"+ Comment" : L"+ 评论",
                                                   el::Tk::kFontBase,
                                                   editor_open ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary};
                              bp.fontSpec = &bf;
                              el::ui::Text(bp);
                            });
                      }
                    });

                // 挂载当前行的已有行级评审评论卡片与线程回复条（fnv1a64 Key 防止碰撞）
                if (!row_key.empty()) {
                  if (auto cit = comments_by_line.find(row_key); cit != comments_by_line.end()) {
                    el::ui::Column(el::Mod().fillMaxWidth().padding(14.f, 4.f).gapSize(4.f), [&]() {
                      size_t cidx = 0;
                      for (const auto* cm_ptr : cit->second) {
                        const std::string ckey = "inline:" + row_key + ":" + std::to_string(cidx++);
                        el::ui::Key(fnv1a64("forge:diff_cm:" + ckey + ":" + cm_ptr->id), [&]() {
                          renderReviewCommentReplyCard(
                              svc, ws, weak_ctrl, snap, *cm_ptr, ckey,
                              active_reply_key, reply_draft, en, pal, true);
                        });
                      }
                    });
                  }
                }

                // 展开当前目标行的行内评论输入提交条
                if (editor_open) {
                  el::ui::Key(fnv1a64("forge:diff_ed:" + row_key), [&]() {
                    auto submitLineComment = [svc, ws, weak_ctrl, file_p = cur_file, ln = row_line_no,
                                              active_line_key, line_draft]() mutable {
                      const std::wstring raw = line_draft.peek();
                      if (isBlankWString(raw)) return;
                      std::string err;
                      if (svc->addLineComment(ws, file_p, ln, utf::wideToUtf8(raw), &err)) {
                        line_draft.set(L"");
                        active_line_key.set({});
                        if (auto c = weak_ctrl.lock()) {
                          c->showToast(c->isEnglish() ? L"Posting line comment…" : L"正在提交行级评论…", false);
                        }
                      } else if (!err.empty()) {
                        if (auto c = weak_ctrl.lock()) c->showBanner(utf::utf8ToWide(err));
                      }
                    };
                    el::ui::Row(
                        el::Mod().fillMaxWidth().background(pal.bg_subtle).padding(12.f, 6.f)
                            .gapSize(6.f).alignItems(el::Align::Center),
                        [&]() {
                          el::ui::InputProps cin;
                          cin.value = line_draft.get();
                          cin.placeholder =
                              en ? (L"Comment on line " + std::to_wstring(row_line_no) + L"…")
                                 : (L"对第 " + std::to_wstring(row_line_no) + L" 行发表评审评论…");
                          cin.size = el::ControlSize::Sm;
                          cin.onChange = [line_draft](std::wstring v) mutable { line_draft.set(std::move(v)); };
                          cin.onSubmit = submitLineComment;
                          el::ui::Input(cin, el::Mod().growWeight(1.f));

                          renderPrimaryActionBtn(
                              pal, en ? L"Comment" : L"提交",
                              snap.action_busy || isBlankWString(line_draft.get()),
                              submitLineComment);
                          renderSecondaryOutlineBtn(
                              pal, en ? L"Cancel" : L"取消", true, false,
                              [active_line_key, line_draft]() mutable {
                                active_line_key.set({});
                                line_draft.set(L"");
                              });
                        });
                  });
                }

                ++rendered;
                if (nl == std::string_view::npos) break;
                pos = nl + 1;
              }

              if (truncated) {
                el::ui::Box(el::Mod().fillMaxWidth().background(pal.bg_subtle).padding(10.f, 6.f), [&]() {
                  el::ui::TextProps tp{
                      en ? L"Showing first 800 lines — click a file above to inspect its diff."
                         : L"已展示前 800 行，可点击上方单个文件查看局部 Diff。",
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  el::ui::Text(tp);
                });
              }
            });
      });
}

}  // namespace

void renderForgePrSwitcherBar(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::ForgeService>& svc,
                              const plugin::ForgePrView& snap,
                              const std::string& ws,
                              const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  const std::string sid = bridge.activeSessionId();
  const auto weak_ctrl = tryWeakController(bridge);

  // 状态 / 排序 / 作者组合筛选器（驱动服务端查询与 8 项 LRU 缓存）
  auto state_filter = el::ui::UseState(std::string{"OPEN"});
  auto sort_newest = el::ui::UseState(true);
  auto author_filter = el::ui::UseState(std::wstring{});
  auto submitted_author = el::ui::UseState(std::string{});
  auto last_switcher_ws = el::ui::UseState(ws);
  if (last_switcher_ws.peek() != ws) {
    last_switcher_ws.mutate() = ws;
    state_filter.mutate() = "OPEN";
    sort_newest.mutate() = true;
    author_filter.mutate().clear();
    submitted_author.mutate().clear();
  }

  plugin::ForgePrListFilter filter;
  filter.state = state_filter.get();
  filter.sort = sort_newest.get() ? "updated" : "oldest";
  filter.author = submitted_author.get();

  const auto lru_res = svc->prListSnapshot(ws, filter);
  const bool use_server_list = (lru_res.fetched_at_ms > 0);
  const std::vector<plugin::ForgePrSummaryItem>& source_list =
      use_server_list ? lru_res.items : snap.open_prs;

  if (source_list.empty() && !lru_res.loading && !use_server_list) return;

  const std::string cur_state = filter.state;
  const std::string author_q = [&]() {
    std::string s = utf::wideToUtf8(author_filter.get());
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!s.empty() && s.front() == '@') s.erase(s.begin());
    return s;
  }();

  std::vector<const plugin::ForgePrSummaryItem*> filtered;
  filtered.reserve(source_list.size());
  for (const auto& pr : source_list) {
    if (!use_server_list) {
      if (cur_state != "ALL" && pr.state != cur_state) continue;
      if (!author_q.empty()) {
        std::string al = pr.author;
        std::transform(al.begin(), al.end(), al.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (al.find(author_q) == std::string::npos) continue;
      }
    }
    filtered.push_back(&pr);
  }
  std::sort(filtered.begin(), filtered.end(), [&](const plugin::ForgePrSummaryItem* a, const plugin::ForgePrSummaryItem* b) {
    if (sort_newest.get()) {
      if (!a->updated_at.empty() && !b->updated_at.empty() && a->updated_at != b->updated_at) {
        return a->updated_at > b->updated_at;
      }
      return a->number > b->number;
    }
    return a->number < b->number;
  });

  std::vector<el::ui::DropdownItem> items;
  items.reserve(filtered.size());
  std::unordered_map<std::string, std::string> pr_urls;
  for (const auto* pr : filtered) {
    std::wstring lbl = L"#" + std::to_wstring(pr->number) + L"  " + utf::utf8ToWide(pr->title);
    if (!pr->author.empty()) lbl += L"  (@" + utf::utf8ToWide(pr->author) + L")";
    if (pr->number == snap.number) lbl = L"✓ " + lbl;
    const std::string id_s = std::to_string(pr->number);
    if (!pr->url.empty()) pr_urls[id_s] = pr->url;
    items.push_back({utf::utf8ToWide(id_s), std::move(lbl)});
  }

  auto triggerServerQuery = [svc, sid, ws](std::string next_state, bool next_newest, std::string next_author) {
    plugin::ForgePrListFilter q;
    q.state = std::move(next_state);
    q.sort = next_newest ? "updated" : "oldest";
    q.author = std::move(next_author);
    svc->requestPrList(sid, ws, std::move(q));
  };

  el::ui::DropdownProps dp;
  dp.items = &items;
  dp.placement = el::Placement::BelowStart;
  dp.minWidth = 280.f;
  const bool is_gitlab = (snap.forge_kind == "gitlab");
  dp.onCommand = [svc, ws, weak_ctrl, is_gitlab, pr_urls = std::move(pr_urls)](std::wstring cmd) {
    const std::string id_s = utf::wideToUtf8(cmd);
    if (auto it = pr_urls.find(id_s); it != pr_urls.end() && !it->second.empty()) {
      if (auto c = weak_ctrl.lock()) {
        const std::wstring prefix =
            (is_gitlab || it->second.find("/-/merge_requests/") != std::string::npos) ? L"MR #" : L"PR #";
        c->openForgeReviewTab(it->second, prefix + cmd);
        return;
      }
    }
    const int num = std::atoi(id_s.c_str());
    if (num <= 0) return;
    std::string err;
    if (!svc->checkoutPullRequest(ws, num, &err) && !err.empty()) {
      if (auto c = weak_ctrl.lock()) c->showBanner(utf::utf8ToWide(err));
    }
  };

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).wrapItems(true).alignItems(el::Align::Center), [&]() {
      el::ui::Dropdown(dp, [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fixedHeight(26.f).padding(8.f, 0.f).gapSize(6.f)
                .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
            pal.bg_surface, pal.bg_hover, 8.f, pal.border_card, 0.5f, {},
            [&]() {
              renderDshIcon(DshIcon::GitFork, 12.f, pal.accent);
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 12.f;
              tf.weight = 500;
              const std::wstring kind_lbl = is_gitlab ? L"MR" : L"PR";
              const std::wstring lbl =
                  lru_res.loading
                      ? (en ? (L"Loading " + kind_lbl + L"s…") : (L"查询 " + kind_lbl + L"…"))
                      : (en ? (kind_lbl + L"s (" + std::to_wstring(filtered.size()) + L")")
                            : (kind_lbl + L" 列表（" + std::to_wstring(filtered.size()) + L" 项）"));
              el::ui::TextProps tp{lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              tp.fontSpec = &tf;
              el::ui::Text(tp);
              renderDshIcon(DshIcon::ChevronDown, 11.f, pal.text_tertiary);
            });
      });

      auto emitFilterChip = [&](std::string val, std::wstring_view label) {
        const bool active = (cur_state == val);
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fixedHeight(24.f).padding(8.f, 0.f).alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            active ? pal.bg_active : pal.bg_subtle, pal.bg_hover, 999.f,
            active ? pal.accent.withAlpha(0.45f) : pal.border_hairline, 0.5f,
            el::ui::makeClickHandler([state_filter, sort_newest, submitted_author, triggerServerQuery,
                                      v = std::move(val)]() mutable {
              state_filter.set(v);
              triggerServerQuery(v, sort_newest.peek(), submitted_author.peek());
            }),
            [&]() {
              el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
              cf.size = 11.f;
              cf.weight = active ? 600 : 400;
              el::ui::TextProps cp{label, el::Tk::kFontBase,
                                   active ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary};
              cp.fontSpec = &cf;
              el::ui::Text(cp);
            });
      };
      emitFilterChip("OPEN", en ? L"Open" : L"开启");
      emitFilterChip("MERGED", en ? L"Merged" : L"已合并");
      emitFilterChip("CLOSED", en ? L"Closed" : L"已关闭");
      emitFilterChip("ALL", en ? L"All" : L"全部");

      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fixedHeight(24.f).padding(7.f, 0.f).alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          pal.bg_subtle, pal.bg_hover, 6.f, pal.border_hairline, 0.5f,
          el::ui::makeClickHandler([state_filter, sort_newest, submitted_author, triggerServerQuery]() mutable {
            const bool next_newest = !sort_newest.peek();
            sort_newest.set(next_newest);
            triggerServerQuery(state_filter.peek(), next_newest, submitted_author.peek());
          }),
          [&]() {
            el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
            sf.size = 11.f;
            el::ui::TextProps sp{sort_newest.get() ? (en ? L"Sort: Updated" : L"按更新")
                                                   : (en ? L"Sort: Oldest" : L"按编号"),
                                 el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            sp.fontSpec = &sf;
            el::ui::Text(sp);
          });

      el::ui::InputProps ain;
      ain.value = author_filter.get();
      ain.placeholder = en ? L"@author (Enter)" : L"按作者筛选(回车)";
      ain.size = el::ControlSize::Sm;
      ain.onChange = [author_filter](std::wstring v) mutable { author_filter.set(std::move(v)); };
      ain.onSubmit = [state_filter, sort_newest, author_filter, submitted_author, triggerServerQuery]() mutable {
        const std::string au = utf::wideToUtf8(author_filter.peek());
        submitted_author.set(au);
        triggerServerQuery(state_filter.peek(), sort_newest.peek(), au);
      };
      el::ui::Input(ain, el::Mod().fixedWidth(124.f));
    });
  });
}

void renderForgeReviewFilesAndSubmitSection(IUiHostBridge& bridge,
                                            const std::shared_ptr<plugin::ForgeService>& svc,
                                            const plugin::ForgePrView& snap,
                                            const std::string& ws,
                                            const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  auto review_body = el::ui::UseState(std::wstring{});
  auto pending_review_submit = el::ui::UseState(false);
  auto diff_panel_open = el::ui::UseState(false);
  auto selected_diff_file = el::ui::UseState(std::string{});
  auto thread_reply_key = el::ui::UseState(std::string{});
  auto thread_reply_draft = el::ui::UseState(std::wstring{});
  const std::string cur_pr_key = ws + "#" + std::to_string(snap.number);
  auto last_pr_key = el::ui::UseState(cur_pr_key);
  if (last_pr_key.peek() != cur_pr_key) {
    last_pr_key.mutate() = cur_pr_key;
    review_body.mutate().clear();
    pending_review_submit.mutate() = false;
    diff_panel_open.mutate() = false;
    selected_diff_file.mutate().clear();
    thread_reply_key.mutate().clear();
    thread_reply_draft.mutate().clear();
  }
  // 异步评审提交结束且无错误时清空评审输入框，失败时保留草稿便于重试
  if (pending_review_submit.peek() && !snap.action_busy) {
    pending_review_submit.mutate() = false;
    if (snap.last_action_error.empty()) review_body.mutate().clear();
  }
  const auto weak_ctrl = tryWeakController(bridge);

  // 1) 变更文件列表、远端 Viewed 审阅进度勾选与远程 Unified Diff 浏览
  if (!snap.changed_files.empty() || snap.number > 0) {
    el::ui::Key(0xF06E1001ULL, [&]() {
      size_t viewed_cnt = 0;
      for (const auto& f : snap.changed_files) {
        if (f.viewed) ++viewed_cnt;
      }
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        // 评审讨论、Diff 行内标注与评论动作插件槽位
        if (auto c = weak_ctrl.lock()) {
          c->uiPluginHost().renderSeat(pal, "forge.diff.comment.actions,forge.diff.line.annotation,forge.review.conversation", 36.f);
        }
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
          const std::wstring hdr =
              (en ? L"Changed Files (" : L"变更文件（") + std::to_wstring(viewed_cnt) + L"/" +
              std::to_wstring(snap.changed_files.size()) + (en ? L" viewed)" : L" 已阅）");
          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
          sf.size = 12.5f;
          sf.weight = 600;
          el::ui::TextProps stp{hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          stp.fontSpec = &sf;
          el::ui::Text(stp, el::Mod().growWeight(1.f));

          if (!diff_panel_open.get()) {
            renderSecondaryOutlineBtn(
                pal, en ? L"View PR Diff" : L"查看 PR Diff", true, snap.diff_loading,
                [svc, ws, has_diff = !snap.unified_diff.empty(), loading = snap.diff_loading,
                 diff_panel_open, selected_diff_file]() mutable {
                  selected_diff_file.set({});
                  diff_panel_open.set(true);
                  if (!has_diff && !loading) svc->requestPrDiff(ws);
                });
          } else {
            renderSecondaryOutlineBtn(
                pal, snap.diff_loading ? (en ? L"Loading…" : L"拉取中…") : (en ? L"Refresh Diff" : L"刷新 Diff"),
                true, snap.diff_loading,
                [svc, ws]() { svc->requestPrDiff(ws); });
            renderSecondaryOutlineBtn(
                pal, en ? L"Hide Diff" : L"收起 Diff", true, false,
                [diff_panel_open]() mutable { diff_panel_open.set(false); });
          }
        });

        size_t fidx = 0;
        const std::string active_file = diff_panel_open.get() ? selected_diff_file.get() : std::string{};
        for (const auto& f : snap.changed_files) {
          el::ui::Key(0xF06E0000ULL + fidx++, [&]() {
            const bool is_selected = (!active_file.empty() && active_file == f.path);
            el::ui::Row(
                el::Mod().fillMaxWidth().fixedHeight(30.f).padding(8.f, 0.f).gapSize(6.f)
                    .background(is_selected ? pal.bg_active : pal.bg_surface)
                    .border(is_selected ? pal.accent.withAlpha(0.55f) : pal.border_hairline, 0.5f)
                    .radius(8.f).alignItems(el::Align::Center),
                [&]() {
                  renderMonochromeCheckbox(
                      pal, L"", f.viewed, false,
                      [svc, ws, p = f.path](bool) { svc->toggleFileViewed(ws, p); });

                  // 点击文件名查看该文件的远程 Unified Diff 片段
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().growWeight(1.f).fixedHeight(26.f).padding(4.f, 0.f).gapSize(6.f)
                          .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                      [svc, ws, p = f.path, has_diff = !snap.unified_diff.empty(), loading = snap.diff_loading,
                       diff_panel_open, selected_diff_file](el::Event& ev) mutable {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          if (diff_panel_open.peek() && selected_diff_file.peek() == p) {
                            diff_panel_open.set(false);
                          } else {
                            selected_diff_file.set(p);
                            diff_panel_open.set(true);
                            if (!has_diff && !loading) svc->requestPrDiff(ws);
                          }
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        const std::wstring path_w = utf::utf8ToWide(f.path);
                        renderFileTypeBadge(path_w, 14.f);
                        el::FontSpec pf = el::Tok::font(el::Tk::kFontMono);
                        pf.size = 11.5f;
                        el::ui::TextProps pp{path_w, el::Tk::kFontMono,
                                             f.viewed ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary};
                        pp.fontSpec = &pf;
                        pp.maxLines = 1;
                        pp.ellipsis = true;
                        el::ui::Text(pp, el::Mod().growWeight(1.f));
                      });

                  const std::wstring diff_s =
                      L"+" + std::to_wstring(f.additions) + L" -" + std::to_wstring(f.deletions);
                  el::FontSpec df = el::Tok::font(el::Tk::kFontMono);
                  df.size = 11.f;
                  el::ui::TextProps dp{diff_s, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                  dp.fontSpec = &df;
                  el::ui::Text(dp);

                  // 保留一键打开本地工作区文件入口
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fixedHeight(22.f).padding(6.f, 0.f).alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      pal.bg_subtle, pal.bg_hover, 6.f, pal.border_hairline, 0.5f,
                      [weak_ctrl, p = utf::utf8ToWide(f.path)](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          if (auto c = weak_ctrl.lock()) c->openFileInDock(p, 0);
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        el::FontSpec of = el::Tok::font(el::Tk::kFontBase);
                        of.size = 11.f;
                        el::ui::TextProps op{en ? L"Open" : L"打开本地",
                                             el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        op.fontSpec = &of;
                        el::ui::Text(op);
                      });
                });
          });
        }

        if (diff_panel_open.get()) {
          el::ui::Key(0xF06E1009ULL, [&]() {
            renderRemoteUnifiedDiffBox(
                svc, ws, weak_ctrl, snap, selected_diff_file.get(), en, pal,
                [selected_diff_file]() mutable { selected_diff_file.set({}); });
          });
        }
      });
    });
  }

  // 2) 代码评审提交区（Approve / Request Changes / Comment）
  if (snap.state == "OPEN") {
    el::ui::Key(0xF06E1002ULL, [&]() {
      el::ui::Column(
          el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 0.5f)
              .radius(12.f).padding(12.f, 10.f).gapSize(8.f),
          [&]() {
            el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
            rf.size = 12.5f;
            rf.weight = 600;
            el::ui::TextProps rp{en ? L"Submit Review" : L"提交代码评审",
                                 el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            rp.fontSpec = &rf;
            el::ui::Text(rp);

            el::ui::InputProps in;
            in.value = review_body.get();
            in.multiline = true;
            in.rows = 3;
            in.placeholder = en ? L"Leave a review comment…" : L"输入评审意见…";
            in.onChange = [review_body](std::wstring v) mutable { review_body.set(std::move(v)); };
            el::ui::Input(in, el::Mod().fillMaxWidth());

            auto doSubmit = [svc, ws, weak_ctrl, review_body, pending_review_submit](const char* decision) mutable {
              const std::string body_u8 = utf::wideToUtf8(review_body.peek());
              std::string err;
              if (svc->submitReview(ws, decision, body_u8, &err)) {
                pending_review_submit.set(true);
                if (auto c = weak_ctrl.lock()) {
                  c->showToast(c->isEnglish() ? L"Submitting review…" : L"正在提交评审…", false);
                }
              } else if (!err.empty()) {
                if (auto c = weak_ctrl.lock()) c->showBanner(utf::utf8ToWide(err));
              }
            };

            const bool body_blank = isBlankWString(review_body.get());
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).wrapItems(true), [&]() {
              renderPrimaryActionBtn(
                  pal, en ? L"Approve" : L"批准通过", snap.action_busy,
                  [doSubmit]() mutable { doSubmit("approve"); });
              renderSecondaryOutlineBtn(
                  pal, en ? L"Comment" : L"仅评论", true, snap.action_busy || body_blank,
                  [doSubmit]() mutable { doSubmit("comment"); });
              renderSecondaryOutlineBtn(
                  pal, en ? L"Request Changes" : L"请求修改", true, snap.action_busy || body_blank,
                  [doSubmit]() mutable { doSubmit("request-changes"); });
            });
          });
    });
  }

  // 3) 统一评审讨论区（每条评论同时支持「回复」与「发给 AI 修改」）
  if (!snap.comments.empty()) {
    el::ui::Key(fnv1a64("forge:review_comments"), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        const std::wstring hdr =
            (en ? L"Review Comments (" : L"评审讨论（") + std::to_wstring(snap.comments.size()) +
            (en ? L")" : L"）");
        el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
        sf.size = 12.5f;
        sf.weight = 600;
        el::ui::TextProps stp{hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        stp.fontSpec = &sf;
        el::ui::Text(stp);

        size_t ridx = 0;
        for (const auto& cm : snap.comments) {
          const std::string ckey = "thread:" + std::to_string(ridx++) + ":" + cm.id;
          el::ui::Key(fnv1a64("forge:thread_cm:" + ckey), [&]() {
            renderReviewCommentReplyCard(
                svc, ws, weak_ctrl, snap, cm, ckey,
                thread_reply_key, thread_reply_draft, en, pal, false);
          });
        }
      });
    });
  }
}

}  // namespace dsh::ui
