#include "ui/views/shell/dock_forge_review.h"

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <cwctype>
#include <vector>

namespace dsh::ui {

namespace {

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

}  // namespace

void renderForgePrSwitcherBar(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::ForgeService>& svc,
                              const plugin::ForgePrView& snap,
                              const std::string& ws,
                              const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  const std::string sid = bridge.activeSessionId();
  const auto weak_ctrl = tryWeakController(bridge);

  // 状态 / 排序 / 作者组合筛选器（对齐原版 0.3.0 服务端查询 + 8 项 LRU 缓存）
  auto state_filter = el::ui::UseState(std::string{"OPEN"});
  auto sort_newest = el::ui::UseState(true);
  auto author_filter = el::ui::UseState(std::wstring{});
  auto submitted_author = el::ui::UseState(std::string{});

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
  dp.onCommand = [svc, ws, weak_ctrl, pr_urls = std::move(pr_urls)](std::wstring cmd) {
    const std::string id_s = utf::wideToUtf8(cmd);
    if (auto it = pr_urls.find(id_s); it != pr_urls.end() && !it->second.empty()) {
      if (auto c = weak_ctrl.lock()) {
        c->openForgeReviewTab(it->second, L"PR #" + cmd);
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
              const std::wstring lbl =
                  lru_res.loading
                      ? std::wstring(en ? L"Loading PRs…" : L"查询 PR…")
                      : ((en ? L"PRs (" : L"PR 列表（") + std::to_wstring(filtered.size()) + (en ? L")" : L" 项）"));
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
  auto last_pr_num = el::ui::UseState(snap.number);
  if (last_pr_num.peek() != snap.number) {
    last_pr_num.mutate() = snap.number;
    review_body.mutate().clear();
  }
  const auto weak_ctrl = tryWeakController(bridge);

  // 1) 变更文件列表与 Viewed 审阅进度勾选
  if (!snap.changed_files.empty()) {
    el::ui::Key(0xF06E1001ULL, [&]() {
      size_t viewed_cnt = 0;
      for (const auto& f : snap.changed_files) {
        if (f.viewed) ++viewed_cnt;
      }
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        const std::wstring hdr =
            (en ? L"Changed Files (" : L"变更文件（") + std::to_wstring(viewed_cnt) + L"/" +
            std::to_wstring(snap.changed_files.size()) + (en ? L" viewed)" : L" 已阅）");
        el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
        sf.size = 12.5f;
        sf.weight = 600;
        el::ui::TextProps stp{hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        stp.fontSpec = &sf;
        el::ui::Text(stp);

        size_t fidx = 0;
        for (const auto& f : snap.changed_files) {
          el::ui::Key(0xF06E0000ULL + fidx++, [&]() {
            el::ui::Row(
                el::Mod().fillMaxWidth().fixedHeight(30.f).padding(8.f, 0.f).gapSize(8.f)
                    .background(pal.bg_surface).border(pal.border_hairline, 0.5f)
                    .radius(8.f).alignItems(el::Align::Center),
                [&]() {
                  renderMonochromeCheckbox(
                      pal, L"", f.viewed, false,
                      [svc, ws, p = f.path](bool) { svc->toggleFileViewed(ws, p); });

                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().growWeight(1.f).fixedHeight(26.f).padding(4.f, 0.f).gapSize(6.f)
                          .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                      [weak_ctrl, p = utf::utf8ToWide(f.path)](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          if (auto c = weak_ctrl.lock()) c->openFileInDock(p, 0);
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
                });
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

            auto doSubmit = [svc, ws, weak_ctrl, review_body](const char* decision) mutable {
              const std::string body_u8 = utf::wideToUtf8(review_body.peek());
              std::string err;
              if (svc->submitReview(ws, decision, body_u8, &err)) {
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
}

}  // namespace dsh::ui
