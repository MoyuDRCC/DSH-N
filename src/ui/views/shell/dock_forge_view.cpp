#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "plugin/services/forge_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/state/app_controller.h"
#include "ui/state/dock_workbench_state.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/shell/dock_forge_review.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>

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

int prStateTagType(bool draft, std::string_view state) noexcept {
  if (draft) return 0;
  if (state == "OPEN") return 1;
  if (state == "MERGED") return 4;
  if (state == "CLOSED") return 3;
  return 0;
}

int mergeStateTagType(std::string_view ms) noexcept {
  if (ms == "CLEAN") return 1;
  if (ms == "DIRTY" || ms == "CONFLICTING") return 3;
  if (ms == "BLOCKED" || ms == "BEHIND" || ms == "UNSTABLE") return 2;
  return 0;
}

int reviewDecisionTagType(std::string_view rd) noexcept {
  if (rd == "APPROVED") return 1;
  if (rd == "CHANGES_REQUESTED") return 3;
  if (rd == "REVIEW_REQUIRED") return 2;
  return 0;
}

std::wstring formatEnumPillText(std::string_view raw) {
  std::string out(raw);
  std::replace(out.begin(), out.end(), '_', ' ');
  return utf::utf8ToWide(out);
}

std::wstring localizePrStateBadge(bool draft, std::string_view state, bool en) {
  if (draft) return en ? L"Draft" : L"草稿";
  if (state == "OPEN") return en ? L"Open" : L"开启";
  if (state == "MERGED") return en ? L"Merged" : L"已合并";
  if (state == "CLOSED") return en ? L"Closed" : L"已关闭";
  return formatEnumPillText(state);
}

std::wstring localizeReviewDecisionBadge(std::string_view rd, bool en) {
  if (rd == "APPROVED") return en ? L"Approved" : L"已批准";
  if (rd == "CHANGES_REQUESTED") return en ? L"Changes requested" : L"请求修改";
  if (rd == "REVIEW_REQUIRED") return en ? L"Review required" : L"待评审";
  return formatEnumPillText(rd);
}

std::wstring localizeMergeStateBadge(std::string_view ms, bool en) {
  if (ms == "CLEAN") return en ? L"Mergeable" : L"可合并";
  if (ms == "DIRTY" || ms == "CONFLICTING") return en ? L"Conflicting" : L"存在冲突";
  if (ms == "BLOCKED") return en ? L"Blocked" : L"受阻";
  if (ms == "BEHIND") return en ? L"Behind" : L"落后基线";
  if (ms == "UNSTABLE") return en ? L"Unstable" : L"检查未通过";
  if (ms == "UNKNOWN") return en ? L"Checking" : L"检测中";
  return formatEnumPillText(ms);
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

std::wstring formatForgeUpdatedAge(int64_t fetched_at_ms, bool en) {
  if (fetched_at_ms <= 0) return {};
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const int64_t diff_sec = std::max<int64_t>(0, (now_ms - fetched_at_ms) / 1000);
  if (diff_sec < 60) return en ? L"Updated just now" : L"刚刚更新";
  if (diff_sec < 3600) {
    const int64_t mins = diff_sec / 60;
    return en ? (std::to_wstring(mins) + L"m ago") : (std::to_wstring(mins) + L" 分钟前");
  }
  if (diff_sec < 86400) {
    const int64_t hrs = diff_sec / 3600;
    return en ? (std::to_wstring(hrs) + L"h ago") : (std::to_wstring(hrs) + L" 小时前");
  }
  const int64_t days = diff_sec / 86400;
  return en ? (std::to_wstring(days) + L"d ago") : (std::to_wstring(days) + L" 天前");
}

// 统一 Forge 面板顶部紧凑工作树状态与快捷创建栏
void renderForgeCompactWorktreeBar(IUiHostBridge& bridge,
                                   const std::shared_ptr<plugin::ForgeService>& forge_svc,
                                   const DshPalette& pal) {
  auto* pmgr = bridge.hostPluginManager();
  if (!pmgr) return;
  auto wt_svc = pmgr->services().get<plugin::WorktreeService>();
  const std::string ws = bridge.activeWorkspaceUtf8();
  if (!wt_svc || ws.empty() || ws.starts_with("ssh://")) return;

  el::ui::Key(fnv1a64("forge:worktree_bar"), [&]() {
    auto slug_draft = el::ui::UseState(std::wstring{});
    const bool en = bridge.isEnglish();
    const std::string sid = bridge.activeSessionId();
    const std::string bind_sid = sid.empty() ? std::string("__forge_dock__") : sid;
    const auto wt_snap = wt_svc->snapshot();
    auto it = wt_snap->by_session.find(sid);
    if (it == wt_snap->by_session.end() && sid.empty()) {
      for (const char* fb_sid : {"__hero_new_session__", "__forge_dock__"}) {
        if (auto fit = wt_snap->by_session.find(fb_sid);
            fit != wt_snap->by_session.end() && fit->second.worktree_path == ws) {
          it = fit;
          break;
        }
      }
    }

    auto* app_ptr = dynamic_cast<AppController*>(&bridge);
    std::weak_ptr<AppController> weak_app = app_ptr ? app_ptr->weak_from_this() : std::weak_ptr<AppController>{};

    auto onWtDone = [weak_app, forge_svc, sid](Result<plugin::WorktreeBindingInfo> r, bool is_exit) {
      if (auto app = weak_app.lock()) {
        static_cast<IUiHostBridge&>(*app).postUi([app, forge_svc, sid, r = std::move(r), is_exit]() {
          if (!r) {
            app->showBanner(utf::utf8ToWide(r.error().message));
          } else {
            const std::string next_ws = is_exit ? r.value().repo_root : r.value().worktree_path;
            app->onWorktreeRootChanged(next_ws);
            if (forge_svc && !next_ws.empty()) forge_svc->requestRefresh(sid, next_ws);
          }
        });
      }
    };

    el::ui::Column(el::Mod().fillMaxWidth().background(pal.bg_subtle).padding(12.f, 8.f).gapSize(6.f), [&]() {
      if (it != wt_snap->by_session.end()) {
        const auto& cur = it->second;
        const std::string exit_sid = it->first;
        el::ui::Key(fnv1a64("forge:wt_bound"), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
            mf.size = 12.f;
            mf.weight = 600;
            const std::wstring br_w = L"⎇ " + utf::utf8ToWide(cur.branch);
            el::ui::TextProps btp{br_w, el::Tk::kFontMono, el::Tk::kColorPrimary};
            btp.fontSpec = &mf;
            el::ui::Text(btp);

            el::FontSpec pf = el::Tok::font(el::Tk::kFontMono);
            pf.size = 11.f;
            const std::wstring path_w = utf::utf8ToWide(cur.worktree_path);
            el::ui::TextProps ptp{path_w, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
            ptp.fontSpec = &pf;
            ptp.maxLines = 1;
            ptp.ellipsis = true;
            el::ui::Text(ptp, el::Mod().growWeight(1.f));

            renderSecondaryOutlineBtn(
                pal, en ? L"Exit Worktree" : L"退出工作树", true, wt_snap->busy,
                [wt_svc, exit_sid, onWtDone]() {
                  wt_svc->exitWorktreeAsync(exit_sid, [onWtDone](auto r) { onWtDone(std::move(r), true); });
                });
          });
        });
      } else {
        el::ui::Key(fnv1a64("forge:wt_unbound"), [&]() {
          const bool use_prefix = app_ptr ? app_ptr->config().worktree_use_branch_prefix : false;
          auto submitCreate = [wt_svc, bind_sid, ws, slug_draft, use_prefix, onWtDone]() mutable {
            std::string slug = utf::wideToUtf8(slug_draft.peek());
            while (!slug.empty() && std::isspace(static_cast<unsigned char>(slug.front()))) slug.erase(slug.begin());
            while (!slug.empty() && std::isspace(static_cast<unsigned char>(slug.back()))) slug.pop_back();
            if (use_prefix && !slug.empty() && !slug.starts_with("dsh/")) {
              slug = "dsh/" + slug;
            }
            slug_draft.set(L"");
            wt_svc->enterWorktreeAsync(bind_sid, ws, slug, {}, [onWtDone](auto r) { onWtDone(std::move(r), false); });
          };
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              el::ui::InputProps in;
              in.value = slug_draft.get();
              in.placeholder = en ? L"Worktree branch slug (optional)" : L"隔离工作树分支名（可选）";
              in.size = el::ControlSize::Sm;
              in.onChange = [slug_draft](std::wstring v) mutable { slug_draft.set(std::move(v)); };
              in.onSubmit = submitCreate;
              el::ui::Input(in, el::Mod().growWeight(1.f));

              renderSecondaryOutlineBtn(
                  pal, wt_snap->busy ? (en ? L"Working…" : L"处理中…") : (en ? L"Create Worktree" : L"新建隔离工作树"),
                  true, wt_snap->busy, submitCreate);
            });
            if (app_ptr) {
              renderMonochromeCheckbox(
                  pal, en ? L"Prefix branch with dsh/" : L"分支名以 dsh/ 开头", use_prefix, false,
                  [weak_app](bool next_v) {
                    if (auto app = weak_app.lock()) app->setWorktreeUseBranchPrefix(next_v);
                  });
            }
          });
        });
      }
    });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
  });
}

}  // namespace

// 统一渲染 Forge 工作区页签与独立 PR / MR 评审页签（standalone_key 非空时以 "url:<url>" 独立评审模式渲染）
void renderForgeSnapshotView(IUiHostBridge& bridge,
                             const std::shared_ptr<plugin::ForgeService>& svc,
                             const DshPalette& pal,
                             const std::string& standalone_key) {
  if (!svc) return;
  auto* app_ptr = dynamic_cast<AppController*>(&bridge);
  std::weak_ptr<AppController> weak_app = app_ptr ? app_ptr->weak_from_this() : std::weak_ptr<AppController>{};
  const bool en = bridge.isEnglish();
  const std::string sid = bridge.activeSessionId();
  const std::string ws = bridge.activeWorkspaceUtf8();
  const bool standalone = !standalone_key.empty();
  const std::string snap_key = standalone ? standalone_key : ws;

  auto inspect_url_draft = el::ui::UseState(std::wstring{});
  auto header_collapsed_manual = el::ui::UseState<int>(0);  // 0=自动 1=强制折叠 -1=强制展开
  auto scrolled_past_48 = el::ui::UseState(false);

  const auto snap = svc->snapshotForWorkspace(snap_key);

  auto last_auto_key = el::ui::UseState(std::string{});
  if (!snap_key.empty() && last_auto_key.peek() != snap_key &&
      snap.readiness == plugin::ForgePrView::Readiness::Idle) {
    last_auto_key.set(snap_key);
    svc->requestRefresh(sid, snap_key);
  }

  auto tr = [&](const wchar_t* zh_s, const wchar_t* en_s) -> std::wstring_view {
    return en ? std::wstring_view(en_s) : std::wstring_view(zh_s);
  };

  // 窄屏（< 520px）下滚动超过 48px 平滑折叠大标题区，附手动折叠/展开按钮
  const float cur_win_w = el::currentWindow() ? el::currentWindow()->size().w : 1280.f;
  const float pane_w = (app_ptr && !app_ptr->isDockFullscreen())
                           ? app_ptr->resolveEffectiveDockWidth(cur_win_w, app_ptr->sidebarWidth())
                           : cur_win_w;
  const bool narrow_pane = (pane_w < 520.f);
  const bool header_collapsed =
      (header_collapsed_manual.get() == 1) ||
      (header_collapsed_manual.get() == 0 && narrow_pane && scrolled_past_48.get());

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    // 顶部 38px 操作栏
    el::ui::Row(
        el::Mod().fillMaxWidth().fixedHeight(38.f).padding(14.f, 0.f, 10.f, 0.f).gapSize(6.f).alignItems(el::Align::Center),
        [&]() {
          renderDshIcon(DshIcon::GitFork, 14.5f, pal.accent);
          const std::wstring hdr_w =
              snap.repo_slug.empty()
                  ? std::wstring(standalone ? tr(L"独立 PR / MR 评审", L"Standalone PR / MR Review")
                                            : tr(L"变更请求与工作树", L"Forge & Worktree"))
                  : (utf::utf8ToWide(snap.repo_slug) +
                     (standalone && snap.number > 0 ? (L" #" + std::to_wstring(snap.number)) : std::wstring{}));
          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
          hf.size = 12.5f;
          hf.weight = 600;
          el::ui::TextProps htp{hdr_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          htp.fontSpec = &hf;
          htp.maxLines = 1;
          htp.ellipsis = true;
          el::ui::Text(htp, el::Mod().growWeight(1.f));

          if (snap.fetched_at_ms > 0) {
            const std::wstring age_w = formatForgeUpdatedAge(snap.fetched_at_ms, en);
            el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
            uf.size = 11.5f;
            el::ui::TextProps utp{age_w, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            utp.fontSpec = &uf;
            utp.wrap = false;
            el::ui::Text(utp);
          }

          if (!standalone) {
            renderSmallIconBtn(
                26.f,
                [&]() {
                  renderDshIcon(header_collapsed ? DshIcon::ChevronDown : DshIcon::ChevronUp,
                                13.f, pal.text_secondary);
                },
                [header_collapsed_manual, header_collapsed]() mutable {
                  header_collapsed_manual.set(header_collapsed ? -1 : 1);
                });
          }

          renderSmallIconBtn(
              28.f,
              [&]() { renderDshIcon(DshIcon::Refresh, 14.5f, pal.text_secondary); },
              [svc, sid, snap_key]() { svc->requestRefresh(sid, snap_key); });
        });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

    // 主 Forge 面板展示独立 PR / MR URL 直达栏（打开为独立 Dock 标签页）+ 紧凑工作树顶栏
    if (!standalone) {
      renderAnimatedDisclosure(!header_collapsed, [&]() {
        el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
          auto openUrlReview = [weak_app, svc, sid, inspect_url_draft]() mutable {
            const std::string u = utf::wideToUtf8(inspect_url_draft.peek());
            if (u.empty()) return;
            inspect_url_draft.set(L"");
            if (auto app = weak_app.lock()) {
              app->openForgeReviewTab(u);
            } else {
              svc->requestInspectUrl(sid, u);
            }
          };
          el::ui::Row(
              el::Mod().fillMaxWidth().background(pal.bg_subtle).padding(12.f, 6.f).gapSize(6.f)
                  .alignItems(el::Align::Center),
              [&]() {
                el::ui::InputProps uin;
                uin.value = inspect_url_draft.get();
                uin.placeholder = tr(L"输入 GitHub PR / GitLab MR 链接，在新页签打开评审…",
                                     L"Open PR / MR URL in a standalone review tab…");
                uin.size = el::ControlSize::Sm;
                uin.onChange = [inspect_url_draft](std::wstring v) mutable { inspect_url_draft.set(std::move(v)); };
                uin.onSubmit = openUrlReview;
                el::ui::Input(uin, el::Mod().growWeight(1.f));
                renderSecondaryOutlineBtn(pal, tr(L"新页签评审", L"Open Tab"), true,
                                          inspect_url_draft.get().empty(), openUrlReview);
              });
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

          // 紧凑工作树管理顶栏（无 PR 时亦可随时创建或退出隔离工作树）
          renderForgeCompactWorktreeBar(bridge, svc, pal);
        });
      });
    }

    if (snap.readiness == plugin::ForgePrView::Readiness::Loading ||
        snap.readiness == plugin::ForgePrView::Readiness::Idle) {
      el::ui::Key(fnv1a64("forge:loading"), [&]() {
        el::ui::Box(
            el::Mod().fillMaxSize().padding(24.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
            [&]() {
              el::ui::TextProps lp{tr(L"正在查询当前分支 PR / MR 状态与 CI 检查…",
                                      L"Fetching current branch PR / MR status & checks…"),
                                   el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              el::ui::Text(lp);
            });
      });
      return;
    }

    if (snap.readiness != plugin::ForgePrView::Readiness::Ready) {
      el::ui::Key(fnv1a64("forge:not_ready"), [&]() {
        el::ui::Column(
            el::Mod().fillMaxSize().padding(24.f).gapSize(10.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
            [&]() {
              const std::wstring msg_w = utf::utf8ToWide(snap.status_message);
              el::ui::TextProps mp{msg_w, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              el::ui::Text(mp);

              if (!snap.sign_in_command.empty()) {
                const std::wstring cmd_w = utf::utf8ToWide(snap.sign_in_command);
                el::ui::TextProps cp{cmd_w, el::Tk::kFontMono, el::Tk::kColorPrimary};
                el::ui::Text(cp);
              }

              renderSecondaryOutlineBtn(
                  pal, tr(L"重新检测", L"Retry"), true, false,
                  [svc, sid, snap_key]() { svc->requestRefresh(sid, snap_key); });
            });
      });
      return;
    }

    el::ui::Key(fnv1a64("forge:ready_scroll"), [&]() {
      el::ui::ScrollProps fsp;
      fsp.onScroll = [scrolled_past_48](float y) mutable {
        const bool past = (y > 48.f);
        if (scrolled_past_48.peek() != past) scrolled_past_48.set(past);
      };
      el::ui::Scroll(fsp, el::Mod().fillMaxSize().padding(14.f), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          // 0) 同仓库多 PR 筛选与快速切换器
          renderForgePrSwitcherBar(bridge, svc, snap, snap_key, pal);

          // 1) PR 概要卡片
          el::ui::Column(
              el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f).padding(14.f, 12.f).gapSize(8.f),
              [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  const std::wstring badge_txt = localizePrStateBadge(snap.draft, snap.state, en);
                  el::ui::TagProps st;
                  st.text = badge_txt;
                  st.type = prStateTagType(snap.draft, snap.state);
                  st.size = el::ControlSize::Sm;
                  st.effect = el::ui::TagEffect::Light;
                  st.round = true;
                  el::ui::Tag(st);

                  const std::wstring num_title =
                      L"#" + std::to_wstring(snap.number) + L"  " + utf::utf8ToWide(snap.title);
                  el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                  tf.size = 13.5f;
                  tf.weight = 600;
                  el::ui::TextProps tp{num_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  tp.fontSpec = &tf;
                  el::ui::Text(tp, el::Mod().growWeight(1.f));
                });

                const std::wstring branch_line =
                    utf::utf8ToWide(snap.head_branch + " → " + snap.base_branch + "   +" +
                                    std::to_string(snap.additions) + " / -" + std::to_string(snap.deletions));
                el::FontSpec bf = el::Tok::font(el::Tk::kFontMono);
                bf.size = 11.5f;
                el::ui::TextProps bp{branch_line, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                bp.fontSpec = &bf;
                el::ui::Text(bp);

                if (!snap.merge_state.empty() || !snap.review_decision.empty()) {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    if (!snap.review_decision.empty()) {
                      const std::wstring rd_txt = localizeReviewDecisionBadge(snap.review_decision, en);
                      el::ui::TagProps rt;
                      rt.text = rd_txt;
                      rt.type = reviewDecisionTagType(snap.review_decision);
                      rt.size = el::ControlSize::Sm;
                      rt.effect = el::ui::TagEffect::Light;
                      rt.round = true;
                      el::ui::Tag(rt);
                    }
                    if (!snap.merge_state.empty()) {
                      const std::wstring ms_txt = localizeMergeStateBadge(snap.merge_state, en);
                      el::ui::TagProps mt;
                      mt.text = ms_txt;
                      mt.type = mergeStateTagType(snap.merge_state);
                      mt.size = el::ControlSize::Sm;
                      mt.effect = el::ui::TagEffect::Light;
                      mt.round = true;
                      el::ui::Tag(mt);
                    }
                  });
                }

                el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
                  if (!snap.url.empty()) {
                    const std::wstring url_w = utf::utf8ToWide(snap.url);
                    renderSecondaryOutlineBtn(
                        pal, tr(L"在浏览器打开", L"Open in Browser"), true, false,
                        [url_w]() { DockWorkbenchState::openExternal(url_w); });
                    if (!standalone && app_ptr) {
                      const std::string pr_u = snap.url;
                      const std::wstring pr_tab_title = L"PR #" + std::to_wstring(snap.number);
                      renderSecondaryOutlineBtn(
                          pal, tr(L"独立页签打开", L"Open Review Tab"), true, false,
                          [weak_app, pr_u, pr_tab_title]() {
                            if (auto app = weak_app.lock()) app->openForgeReviewTab(pr_u, pr_tab_title);
                          });
                    }
                  }

                  if (standalone && snap.number > 0 && !ws.empty()) {
                    renderSecondaryOutlineBtn(
                        pal, tr(L"检出到本地", L"Checkout"), true, snap.action_busy,
                        [svc, ws, num = snap.number, weak_app]() {
                          std::string err;
                          if (!svc->checkoutPullRequest(ws, num, &err) && !err.empty()) {
                            if (auto app = weak_app.lock()) app->showBanner(utf::utf8ToWide(err));
                          }
                        });
                  }

                  if (snap.state == "OPEN" && snap.draft) {
                    renderSecondaryOutlineBtn(
                        pal, snap.action_busy ? tr(L"处理中…", L"Working…") : tr(L"转为正式评审", L"Ready for Review"),
                        true, snap.action_busy,
                        [svc, snap_key, weak_app]() {
                          std::string err;
                          if (!svc->markPullRequestReady(snap_key, &err) && !err.empty()) {
                            if (auto app = weak_app.lock()) app->showBanner(utf::utf8ToWide(err));
                          }
                        });
                  } else if (snap.state == "OPEN" && snap.merge_state == "CLEAN") {
                    renderSecondaryOutlineBtn(
                        pal, snap.action_busy ? tr(L"合并中…", L"Merging…") : tr(L"合并 PR", L"Merge PR"),
                        true, snap.action_busy,
                        [svc, snap_key, weak_app]() {
                          std::string err;
                          if (!svc->mergePullRequest(snap_key, "merge", &err) && !err.empty()) {
                            if (auto app = weak_app.lock()) app->showBanner(utf::utf8ToWide(err));
                          }
                        });
                    renderSecondaryOutlineBtn(
                        pal, tr(L"压缩合并", L"Squash & Merge"), true, snap.action_busy,
                        [svc, snap_key, weak_app]() {
                          std::string err;
                          if (!svc->mergePullRequest(snap_key, "squash", &err) && !err.empty()) {
                            if (auto app = weak_app.lock()) app->showBanner(utf::utf8ToWide(err));
                          }
                        });
                  }

                  if (snap.checks_rollup == "failure") {
                    renderSecondaryOutlineBtn(
                        pal, tr(L"重跑失败检查", L"Rerun Checks"), true, snap.action_busy,
                        [svc, snap_key, weak_app]() {
                          std::string err;
                          if (!svc->rerunChecks(snap_key, &err) && !err.empty()) {
                            if (auto app = weak_app.lock()) app->showBanner(utf::utf8ToWide(err));
                          }
                        });
                    renderPrimaryActionBtn(
                        pal, tr(L"让 AI 排查失败检查", L"Ask AI to Fix Failing Checks"), false,
                        [weak_app, num = snap.number]() {
                          if (auto app = weak_app.lock()) {
                            app->appendComposerDraft(
                                app->isEnglish()
                                    ? (L"Inspect the failing CI checks on PR #" + std::to_wstring(num) + L" and propose fixes.\n")
                                    : (L"请检查当前分支 PR #" + std::to_wstring(num) + L" 中失败的 CI 检查项并给出修复方案。\n"));
                          }
                        });
                  }
                });

                if (!snap.last_action_error.empty()) {
                  const std::wstring err_w = utf::utf8ToWide(snap.last_action_error);
                  el::ui::TextProps ep{err_w, el::Tk::kFontBase, el::Tk::kColorDanger};
                  ep.selectable = true;
                  el::ui::Text(ep);
                }
              });

          // 2) CI Checks 列表
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
            const std::wstring ck_hdr =
                std::wstring(tr(L"状态检查 (", L"Checks (")) + std::to_wstring(snap.checks.size()) + L")";
            el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
            sf.size = 12.5f;
            sf.weight = 600;
            el::ui::TextProps stp{ck_hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            stp.fontSpec = &sf;
            el::ui::Text(stp);

            if (snap.checks.empty()) {
              el::ui::TextProps ep{tr(L"暂无 CI 状态检查记录", L"No status checks reported"),
                                   el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              el::ui::Text(ep);
            } else {
              size_t ck_idx = 0;
              for (const auto& ck : snap.checks) {
                el::ui::Key(ck_idx++, [&]() {
                  const std::wstring name_w = utf::utf8ToWide(
                      ck.workflow.empty() ? ck.name : (ck.workflow + " / " + ck.name));
                  const std::wstring url_w = utf::utf8ToWide(ck.url);

                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fillMaxWidth().minSize(0.f, 32.f).padding(10.f, 4.f).gapSize(8.f).alignItems(el::Align::Center)
                          .cursorShape(url_w.empty() ? el::CursorShape::Arrow : el::CursorShape::Hand),
                      pal.bg_surface, url_w.empty() ? pal.bg_surface : pal.bg_hover, 8.f, pal.border_card, 1.f,
                      [url_w](el::Event& ev) {
                        if (!url_w.empty() && ev.type == el::EventType::PointerDown && ev.button == 0) {
                          DockWorkbenchState::openExternal(url_w);
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        if (ck.state == "success") {
                          renderDshIcon(DshIcon::CheckMark, 14.f, pal.success);
                        } else if (ck.state == "failure") {
                          renderDshIcon(DshIcon::CloseCircle, 14.f, pal.danger);
                        } else {
                          renderStateDot(SessionDotState::Ongoing, pal.warning, 14.f);
                        }
                        el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                        nf.size = 12.5f;
                        el::ui::TextProps np{name_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        np.fontSpec = &nf;
                        np.maxLines = 1;
                        np.ellipsis = true;
                        el::ui::Text(np, el::Mod().growWeight(1.f));
                      });
                });
              }
            }
          });

          // 3) 变更文件 Viewed 清单与代码评审提交区
          renderForgeReviewFilesAndSubmitSection(bridge, svc, snap, snap_key, pal);

          // 4) 评审讨论列表（支持一键发给 AI 修改）
          if (!snap.comments.empty()) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
              const std::wstring cm_hdr =
                  std::wstring(tr(L"评审意见 (", L"Review Comments (")) +
                  std::to_wstring(snap.comments.size()) + L")";
              el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
              sf.size = 12.5f;
              sf.weight = 600;
              el::ui::TextProps stp{cm_hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              stp.fontSpec = &sf;
              el::ui::Text(stp);

              size_t cm_idx = 0;
              for (const auto& cm : snap.comments) {
                el::ui::Key(cm_idx++, [&]() {
                  el::ui::Column(
                      el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(6.f),
                      [&]() {
                        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                          std::string loc = cm.author.empty() ? "reviewer" : ("@" + cm.author);
                          if (!cm.path.empty()) {
                            loc += " · " + cm.path + (cm.line > 0 ? (":" + std::to_string(cm.line)) : "");
                          }
                          const std::wstring loc_w = utf::utf8ToWide(loc);
                          el::FontSpec af = el::Tok::font(el::Tk::kFontMono);
                          af.size = 11.5f;
                          af.weight = 600;
                          el::ui::TextProps ap{loc_w, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                          ap.fontSpec = &af;
                          ap.maxLines = 1;
                          ap.ellipsis = true;
                          el::ui::Text(ap, el::Mod().growWeight(1.f));

                          if (cm.resolved) {
                            el::ui::TagProps rt;
                            rt.text = tr(L"已解决", L"Resolved");
                            rt.type = 1;
                            rt.size = el::ControlSize::Sm;
                            rt.effect = el::ui::TagEffect::Light;
                            rt.round = true;
                            el::ui::Tag(rt);
                          }

                          renderSecondaryOutlineBtn(
                              pal, tr(L"发给 AI 修改", L"Send to AI"), true, false,
                              [weak_app, cm]() {
                                if (auto app = weak_app.lock()) {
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
                        el::FontSpec bf2 = el::Tok::font(el::Tk::kFontBase);
                        bf2.size = 12.5f;
                        el::ui::TextProps btp{body_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        btp.fontSpec = &bf2;
                        btp.selectable = true;
                        el::ui::Text(btp, el::Mod().fillMaxWidth());
                      });
                });
              }
            });
          }
        });
      });
    });
  });
}

void renderForgeDockTab(IUiHostBridge& bridge,
                        const std::shared_ptr<plugin::ForgeService>& svc,
                        const DshPalette& pal) {
  renderForgeSnapshotView(bridge, svc, pal, {});
}

void renderForgeReviewDockTab(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const el::dock::DockTab& tab) {
  if (!ctrl || !ctrl->hostPluginManager()) return;
  auto svc = ctrl->hostPluginManager()->services().get<plugin::ForgeService>();
  if (!svc) {
    el::ui::Box(
        el::Mod().fillMaxSize().padding(24.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
        [&]() {
          el::ui::TextProps tp{ctrl->tr(L"请先在插件中心启用「变更请求与工作树」插件。",
                                        L"Enable the Change requests & worktrees plugin first."),
                               el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          el::ui::Text(tp);
        });
    return;
  }
  const std::string key = utf::wideToUtf8(tab.contentId);
  el::ui::Key(fnv1a64("forge_review_tab:" + key), [&]() {
    renderForgeSnapshotView(*ctrl, svc, pal, key);
  });
}

}  // namespace dsh::ui
