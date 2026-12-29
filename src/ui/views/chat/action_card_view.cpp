#include "ui/views/chat/action_card_view.h"

#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/composer_prompts_view.h"
#include "ui/views/chat/chat_selection_index.h"
#include "ui/views/chat/plugin_recommendation_card.h"
#include <filesystem>

#include "base/utf.h"
#include "plugin/services/action_cards_service.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwctype>
#include <string>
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

// 按 CJK 感知显示宽度折叠长简介（宽字符计 2 单位，ASCII 计 1 单位，默认阈值 260）
std::wstring foldBriefByDisplayWidth(const std::wstring& text, int limit, bool& was_folded) {
  was_folded = false;
  int width = 0;
  size_t cut_pos = text.size();
  for (size_t i = 0; i < text.size(); ++i) {
    const int w = (text[i] >= 0x1100) ? 2 : 1;
    if (width + w > limit) {
      cut_pos = i;
      was_folded = true;
      break;
    }
    width += w;
  }
  if (!was_folded) return text;
  std::wstring out = text.substr(0, cut_pos);
  while (!out.empty() && (out.back() == L' ' || out.back() == L'\n' || out.back() == L'\r' || out.back() == L'\t')) {
    out.pop_back();
  }
  out += L"…";
  return out;
}

}  // namespace

// 预检是否存在 action-card 围栏：已换行行精确匹配 action-card，仅未换行的流式末行允许其前缀，避免 ```asm/```awk 等误触互转
static bool hasActionCardFenceCandidateW(std::wstring_view raw, bool is_streaming) noexcept {
  constexpr std::wstring_view kTag = L"action-card";
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t nl = raw.find(L'\n', pos);
    const bool is_last_line = (nl == std::wstring_view::npos);
    const size_t end = is_last_line ? raw.size() : nl;
    size_t i = pos;
    while (i < end && (raw[i] == L' ' || raw[i] == L'\t')) ++i;
    if (end - i >= 3 && (raw[i] == L'`' || raw[i] == L'~')) {
      const wchar_t fc = raw[i];
      size_t j = i;
      while (j < end && raw[j] == fc) ++j;
      if (j - i >= 3) {
        while (j < end && (raw[j] == L' ' || raw[j] == L'\t')) ++j;
        if (j < end && (raw[j] == L'a' || raw[j] == L'A')) {
          std::wstring_view info = raw.substr(j, end - j);
          while (!info.empty() && (info.back() == L'\r' || info.back() == L' ' || info.back() == L'\t')) {
            info.remove_suffix(1);
          }
          if (containsInsensitiveW(info, kTag)) return true;
          if (is_streaming && is_last_line && info.size() < kTag.size()) {
            bool prefix_match = true;
            for (size_t k = 0; k < info.size(); ++k) {
              if (std::towlower(info[k]) != kTag[k]) {
                prefix_match = false;
                break;
              }
            }
            if (prefix_match) return true;
          }
        }
      }
    }
    if (is_last_line) break;
    pos = nl + 1;
  }
  return false;
}

std::wstring stripActionCardFencesForDisplay(const std::wstring& raw_markdown, bool is_streaming) {
  if (!hasActionCardFenceCandidateW(raw_markdown, is_streaming)) {
    return raw_markdown;
  }
  const std::string utf8 = utf::wideToUtf8(raw_markdown);
  const auto extracted = plugin::extractActionCardFences(utf8, "stream", is_streaming);
  return utf::utf8ToWide(extracted.cleaned_markdown);
}

void renderAssistantActionCards(const std::shared_ptr<AppController>& ctrl,
                                const ChatDisplayItem& item,
                                const DshPalette& pal) {
  // 同时支持 ``` 与 ~~~ 代码围栏，并先做大小写无关 action-card 零分配预检
  if (!ctrl->config().action_cards_enabled ||
      ctrl->activeSubagentLineage().is_subagent ||
      (item.body.find(L"```") == std::wstring::npos &&
       item.body.find(L"~~~") == std::wstring::npos) ||
      !containsInsensitiveW(item.body, L"action-card")) {
    return;
  }

  const std::string base_id =
      !item.assistant_msg_id.empty() ? item.assistant_msg_id : ("seq-" + std::to_string(item.seq));
  const auto extracted =
      plugin::extractActionCardFences(utf::wideToUtf8(item.body), base_id, false);
  if (extracted.proposals.empty()) return;

  auto ac_svc = ctrl->pluginManager().services().get<plugin::ActionCardsService>();
  const std::string sid = ctrl->activeSessionId();

  // 每条回答最多展示首个合法的顶层推荐卡片；已忽略卡片保留静默落定态不凭空消失
  const auto& prop = extracted.proposals.front();
  const auto decision = ac_svc ? ac_svc->findDecision(sid, prop.card_id) : std::nullopt;
  if (prop.action == "enable_official_plugin") {
    // 官方插件与官方应用连接器推荐卡片交由专用 5 状态矩阵视图渲染
    renderOfficialPluginRecommendationCard(ctrl, ctrl->connectorsController(), item, prop, decision, pal);
    return;
  }

  const std::string phase = decision.has_value() ? decision->phase : std::string{};
  const bool is_dismissed = (phase == "dismissed");
  const bool is_failed = (phase == "failed" || phase == "error");
  const std::wstring title_w = utf::utf8ToWide(prop.title);
  const std::wstring brief_w = utf::utf8ToWide(prop.brief);

  // 按 card_id 独立键控状态，避免切换卡片/会话时继承旧位置选择与展开态
  el::ui::Key(fnv1a64("ac:" + prop.card_id), [&]() {
    const std::string slot_raw = llm::jsonStrOr(prop.details, "slot");
    const std::string init_slot =
        !slot_raw.empty() ? slot_raw : llm::jsonStrOr(prop.details, "location", "sidebar-right");
    auto loc_st = el::ui::UseState<std::string>(init_slot == "dock" ? "sidebar-right"
                                                : (init_slot == "sidebar" ? "sidebar-left" : init_slot));
    auto custom_loc = el::ui::UseState<std::wstring>(std::wstring{});
    auto brief_expanded = el::ui::UseState(false);
    auto init_expanded = el::ui::UseState(false);
    const bool notice_is_open = !ctrl->isActionCardNoticeDismissed();

    el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(is_dismissed ? pal.bg_subtle : pal.bg_surface)
          .border(is_dismissed ? pal.border_hairline : pal.border_card, 0.5f)
          .radius(16.f)
          .padding(14.f, 12.f)
          .gapSize(8.f)
          .opacity(is_dismissed ? 0.72f : 1.f),
      [&]() {
        // 卡片标题行
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          renderDshIcon(DshIcon::Sparkle, 15.f, is_dismissed ? pal.text_tertiary : pal.accent);
          el::ui::Box(el::Mod().growWeight(1.f), [&]() {
            el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
            tf.size = 13.5f;
            tf.weight = 600;
            el::ui::TextProps tp{title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            tp.fontSpec = &tf;
            el::ui::Text(tp);
          });

          if (is_dismissed) {
            el::ui::TagProps dt;
            dt.text = ctrl->tr(L"已忽略", L"Dismissed");
            dt.size = el::ControlSize::Sm;
            dt.effect = el::ui::TagEffect::Plain;
            el::ui::Tag(dt);
          }
        });

        if (!brief_w.empty()) {
          bool needs_fold = false;
          const std::wstring folded_w = foldBriefByDisplayWidth(brief_w, 260, needs_fold);
          const bool expanded = brief_expanded.get();
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
            el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
            bf.size = 12.5f;
            el::ui::TextProps bp{(!needs_fold || expanded) ? brief_w : folded_w,
                                 el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            bp.fontSpec = &bf;
            el::ui::Text(bp, el::Mod().fillMaxWidth());

            if (needs_fold) {
              el::ui::Box(
                  el::Mod().cursorShape(el::CursorShape::Hand),
                  [brief_expanded](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      brief_expanded.set(!brief_expanded.peek());
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                    tf.size = 12.f;
                    tf.weight = 500;
                    el::ui::TextProps tp{expanded ? ctrl->tr(L"收起", L"Show less")
                                                  : ctrl->tr(L"展开全部", L"Show more"),
                                         el::Tk::kFontBase, el::Tk::kColorPrimary};
                    tp.fontSpec = &tf;
                    el::ui::Text(tp);
                  });
            }
          });
        }

        // 展示 create_personalized_page 的 initialContent 摘要与可展开详情
        if (prop.action == "create_personalized_page" && !is_dismissed &&
            prop.details.contains("initialContent") && prop.details["initialContent"].is_string()) {
          const std::wstring init_w = utf::utf8ToWide(prop.details["initialContent"].get<std::string>());
          if (!init_w.empty()) {
            bool init_folded = false;
            const std::wstring folded_init = foldBriefByDisplayWidth(init_w, 160, init_folded);
            const bool show_full_init = !init_folded || init_expanded.get();
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(3.f), [&]() {
              el::FontSpec icf = el::Tok::font(el::Tk::kFontBase);
              icf.size = 12.f;
              el::ui::TextProps icp{show_full_init ? init_w : folded_init,
                                    el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              icp.fontSpec = &icf;
              icp.wrap = true;
              el::ui::Text(icp, el::Mod().fillMaxWidth());
              if (init_folded) {
                el::ui::Box(
                    el::Mod().cursorShape(el::CursorShape::Hand),
                    el::ui::makeClickHandler([init_expanded]() mutable {
                      init_expanded.set(!init_expanded.peek());
                    }),
                    [&]() {
                      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                      tf.size = 11.5f;
                      tf.weight = 500;
                      el::ui::TextProps tp{show_full_init ? ctrl->tr(L"收起内容", L"Show less")
                                                          : ctrl->tr(L"展开内容", L"Show more"),
                                           el::Tk::kFontBase, el::Tk::kColorPrimary};
                      tp.fontSpec = &tf;
                      el::ui::Text(tp);
                    });
              }
            });
          }
        }
        if (is_failed) {
          const std::wstring err_text =
              (decision.has_value() && decision->data.is_object() &&
               decision->data.contains("error") && decision->data["error"].is_string() &&
               !decision->data["error"].get<std::string>().empty())
                  ? utf::utf8ToWide(decision->data["error"].get<std::string>())
                  : std::wstring(ctrl->tr(L"执行失败，可点击重试", L"Action failed. You can retry."));
          el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
          ef.size = 12.f;
          el::ui::TextProps ep{err_text, el::Tk::kFontBase, el::Tk::kColorDanger};
          ep.fontSpec = &ef;
          ep.wrap = true;
          el::ui::Text(ep, el::Mod().fillMaxWidth());
        }

        // create_personalized_page 目标挂载位置选择器（右侧边栏 / 独立页面 / 左侧边栏 / 自定义 + 说明折叠）
        if (prop.action == "create_personalized_page" && !is_dismissed &&
            phase != "installed" && phase != "creating") {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).wrapItems(true).alignItems(el::Align::Center), [&]() {
              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
              lf.size = 12.f;
              el::ui::TextProps lp{ctrl->tr(L"展示位置", L"Placement"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              lp.fontSpec = &lf;
              el::ui::Text(lp);

              auto locPill = [&](const char* val, std::wstring_view lbl) {
                const bool sel = (loc_st.get() == val);
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedHeight(24.f).padding(9.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    sel ? pal.bg_preview_badge : pal.bg_subtle,
                    sel ? pal.bg_preview_badge : pal.bg_hover,
                    6.f, sel ? pal.accent.withAlpha(0.45f) : pal.border_hairline, 1.f,
                    [loc_st, v = std::string(val)](el::Event& ev) mutable {
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        loc_st.set(v);
                        ev.stop();
                        return true;
                      }
                      return false;
                    },
                    [&]() {
                      el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                      pf.size = 12.f;
                      pf.weight = sel ? 600 : 400;
                      el::ui::TextProps pp{lbl, el::Tk::kFontBase, sel ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary};
                      pp.fontSpec = &pf;
                      el::ui::Text(pp);
                    });
              };
              locPill("sidebar-right", ctrl->tr(L"右侧边栏", L"Right sidebar"));
              locPill("page", ctrl->tr(L"独立页面", L"Standalone page"));
              locPill("sidebar-left", ctrl->tr(L"左侧边栏", L"Left sidebar"));
              locPill("custom", ctrl->tr(L"自定义", L"Custom"));
            });

            if (loc_st.get() == "custom") {
              el::ui::InputProps cip;
              cip.value = custom_loc.get();
              cip.placeholder = ctrl->tr(L"描述希望挂载的位置…", L"Describe custom placement…");
              cip.size = el::ControlSize::Sm;
              cip.onChange = [custom_loc](std::wstring v) mutable { custom_loc.set(std::move(v)); };
              el::ui::Input(cip, el::Mod().fillMaxWidth());
            }

            el::ui::Row(
                el::Mod().gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                [ctrl, notice_is_open](el::Event& ev) {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ctrl->setActionCardNoticeDismissed(notice_is_open);
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  renderDshIcon(DshIcon::InfoCircle, 12.f, pal.warning);
                  el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                  nf.size = 11.5f;
                  el::ui::TextProps np{ctrl->tr(L"关于创造模式生成", L"About Creator Mode"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                  np.fontSpec = &nf;
                  el::ui::Text(np);
                  renderSpringChevron(notice_is_open, 10.f, pal.text_tertiary, false);
                });
            renderAnimatedDisclosure(notice_is_open, [&]() {
              el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
              df.size = 11.5f;
              el::ui::TextProps dp{
                  ctrl->tr(L"将在新会话中使用创造模式生成本地扩展，生成耗时较长且会消耗较多 Token，完成后可随时在插件中心停用或卸载。",
                           L"This opens a new Creator Mode session to build a local extension. Generation may take several minutes and consume significant tokens; you can disable or remove it anytime in Plugins."),
                  el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              dp.fontSpec = &df;
              el::ui::Text(dp, el::Mod().fillMaxWidth().padding(4.f, 0.f));
            });
          });
        }

        // 右对齐底部动作区（已忽略态静默落定，不提供恢复按钮）
        if (!is_dismissed) el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::ui::Box(el::Mod().growWeight(1.f));

          if (prop.action == "create_personalized_page") {
            if (phase == "installed") {
              el::ui::TagProps st_tag;
              st_tag.text = ctrl->tr(L"已完成创建", L"Created");
              st_tag.size = el::ControlSize::Sm;
              st_tag.effect = el::ui::TagEffect::Plain;
              el::ui::Tag(st_tag);
              renderSecondaryOutlineBtn(
                  pal, ctrl->tr(L"插件中心", L"Plugins"), true, false,
                  [ctrl]() { ctrl->openPluginsPage(); });
            } else if (phase == "restored" || phase == "undone") {
              el::ui::TagProps st_tag;
              st_tag.text = ctrl->tr(L"已撤销", L"Undone");
              st_tag.size = el::ControlSize::Sm;
              st_tag.effect = el::ui::TagEffect::Plain;
              el::ui::Tag(st_tag);
            } else if (phase == "creating") {
              el::ui::TagProps st_tag;
              st_tag.text = ctrl->tr(L"已进入创造模式", L"Started in Creator Mode");
              st_tag.size = el::ControlSize::Sm;
              st_tag.effect = el::ui::TagEffect::Plain;
              el::ui::Tag(st_tag);
              renderSecondaryOutlineBtn(
                  pal, ctrl->tr(L"取消", L"Cancel"), true, false,
                  [ctrl, cid = prop.card_id, act = prop.action, title = prop.title, det = prop.details]() {
                    nlohmann::json d = det.is_object() ? det : nlohmann::json::object();
                    if (!title.empty()) d["title"] = title;
                    // 创建中取消进入 cancelled 态保留重试入口，而非永久 dismiss
                    ctrl->actOnActionCard(cid, act, "cancel", std::move(d));
                  });
            } else {
              const std::string cur_loc = loc_st.get();
              const std::wstring cur_custom = custom_loc.get();
              bool custom_blank = true;
              for (wchar_t ch : cur_custom) {
                if (!std::iswspace(ch)) { custom_blank = false; break; }
              }
              const bool disable_create = (cur_loc == "custom" && custom_blank);
              renderSecondaryOutlineBtn(
                  pal, ctrl->tr(L"暂不需要", L"Not now"), true, false,
                  [ctrl, cid = prop.card_id, act = prop.action, title = prop.title, det = prop.details]() {
                    nlohmann::json d = det.is_object() ? det : nlohmann::json::object();
                    if (!title.empty()) d["title"] = title;
                    ctrl->actOnActionCard(cid, act, "dismiss", std::move(d));
                  });
              renderPrimaryActionBtn(
                  pal, (is_failed || phase == "cancelled") ? ctrl->tr(L"重试生成", L"Retry") : ctrl->tr(L"使用创造模式生成", L"Create Extension"),
                  disable_create,
                  [ctrl, cid = prop.card_id, act = prop.action, title = prop.title,
                   brief = prop.brief, det = prop.details, loc = cur_loc, custom = cur_custom]() {
                    nlohmann::json merged = det.is_object() ? det : nlohmann::json::object();
                    const std::string orig_slot =
                        (merged.contains("slot") && merged["slot"].is_string()) ? merged["slot"].get<std::string>() : std::string{};
                    if (!orig_slot.empty()) merged["fallbackSlot"] = orig_slot;
                    merged["title"] = title;
                    merged["brief"] = brief;
                    merged["slot"] = loc;
                    merged["location"] = loc;
                    if (loc == "custom" && !custom.empty()) {
                      merged["customLocation"] = utf::wideToUtf8(custom);
                    }
                    ctrl->actOnActionCard(cid, act, "create", std::move(merged));
                  });
            }
          } else {
            renderSecondaryOutlineBtn(
                pal, ctrl->tr(L"忽略", L"Dismiss"), true, false,
                [ctrl, cid = prop.card_id, act = prop.action, title = prop.title, det = prop.details]() {
                  nlohmann::json d = det.is_object() ? det : nlohmann::json::object();
                  if (!title.empty()) d["title"] = title;
                  ctrl->actOnActionCard(cid, act, "dismiss", std::move(d));
                });
          }
        });
      });
  });
}

void renderTurnFeedbackDialog(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto& pending = ctrl->pendingFeedbackModal();
  auto seen_key = el::ui::UseState<uint64_t>(0);
  auto fb_cats = el::ui::UseState(std::vector<std::string>{});
  auto fb_note = el::ui::UseState(std::wstring{});

  const bool open = pending.has_value();
  const int rating = open ? pending->rating : 0;
  const uint64_t item_stable_id = open ? pending->stable_id : 0;
  const uint64_t cur_key = open ? ((item_stable_id << 2) ^ static_cast<uint64_t>(rating > 0 ? 1 : (rating < 0 ? 2 : 3))) : 0;
  if (open && seen_key.peek() != cur_key) {
    seen_key.set(cur_key);
    fb_cats.set({});
    fb_note.set({});
  }

  struct FbCat {
    const char* id;
    const wchar_t* zh;
    const wchar_t* en;
  };
  // 7 项单选标准分类与文案
  static constexpr FbCat kCanonicalCats[] = {
      {"task-result", L"任务结果", L"Task result"},
      {"instruction-following", L"指令理解与遵循", L"Instruction understanding & following"},
      {"product-interaction", L"产品功能与交互", L"Product features & interaction"},
      {"service-stability", L"稳定性和速度", L"Stability & speed"},
      {"resource-cost", L"资源使用与费用", L"Resource usage & cost"},
      {"security-privacy-permission", L"安全隐私与权限", L"Security, privacy & permission"},
      {"other", L"其他", L"Other"},
  };
  const FbCat* cat_list = kCanonicalCats;

  el::ui::DialogProps fdp;
  fdp.title = ctrl->tr(L"提交反馈", L"Submit feedback");
  fdp.width = 488.f;
  fdp.onClose = [ctrl]() { ctrl->closeFeedbackDialog(); };
  el::ui::Dialog(
      fdp,
      [&]() {
        if (!open) return;
        const auto cur_cats = fb_cats.get();
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).wrapItems(true), [&]() {
            for (int ci = 0; ci < 7; ++ci) {
              const std::string cid = cat_list[ci].id;
              const bool sel = std::find(cur_cats.begin(), cur_cats.end(), cid) != cur_cats.end();
              // 选中为高对比反色填充，未选中透明底 + 0.5px 边框
              const el::Color chip_bg = sel ? pal.text_primary : el::Color(0u);
              const el::Color chip_hov = sel ? pal.text_primary : pal.bg_hover;
              const el::Color chip_bd = sel ? pal.text_primary : pal.border_card;
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(30.f).padding(12.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  chip_bg, chip_hov, 8.f, chip_bd, 0.5f,
                  [fb_cats, cid, sel](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      fb_cats.set(sel ? std::vector<std::string>{} : std::vector<std::string>{cid});
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                    cf.size = 13.f;
                    cf.weight = sel ? 500 : 400;
                    const el::Color fg = sel ? (ctrl->isDarkTheme() ? el::Color(0xFF0F1115u) : el::Color(0xFFFFFFFFu))
                                             : pal.text_secondary;
                    el::ui::PaintBoxProps pb;
                    const std::wstring lbl(ctrl->tr(cat_list[ci].zh, cat_list[ci].en));
                    pb.measure = [lbl, cf](const el::Constraints&) -> el::Size {
                      const auto m = el::shaper().measure(lbl, cf, el::kInfinity, false);
                      return {std::ceil(m.width), 18.f};
                    };
                    pb.paint = [lbl, cf, fg](el::Canvas& cv, const el::Rect& r) {
                      el::paintText(cv, lbl, cf, r, fg, el::Align::Center, false, false);
                    };
                    el::ui::PaintBox(pb);
                  });
            }
          });

          el::ui::InputProps nip;
          nip.value = fb_note.get();
          nip.placeholder = ctrl->tr(
              L"欢迎补充具体问题或建议（提交内容会包括当前对话的日志）…",
              L"Share details or suggestions (Your submission will include the current conversation log.)…");
          nip.multiline = true;
          nip.onChange = [fb_note](std::wstring v) mutable { fb_note.set(std::move(v)); };
          el::ui::Input(nip, el::Mod().fillMaxWidth().minSize(0.f, 116.f));
        });
      },
      open,
      [&]() {
        el::ui::ButtonProps ok;
        ok.label = ctrl->tr(L"提交反馈", L"Submit feedback");
        ok.type = el::ui::ButtonType::Primary;
        ok.onClick = [ctrl, item_stable_id, rating, fb_cats, fb_note]() {
          if (item_stable_id != 0 && rating != 0) {
            ctrl->setItemFeedback(item_stable_id, rating, fb_cats.peek(), utf::wideToUtf8(fb_note.peek()));
          } else {
            ctrl->recordSessionFeedback(fb_cats.peek(), utf::wideToUtf8(fb_note.peek()));
          }
          ctrl->closeFeedbackDialog();
        };
        el::ui::Button(ok, el::Mod().fillMaxWidth().fixedHeight(40.f));
      });
}

void renderAttachmentLightbox(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<std::wstring> lightbox_path) {
  const std::wstring cur = lightbox_path.get();
  const std::wstring fname = cur.empty() ? std::wstring{} : std::filesystem::path(cur).filename().wstring();
  auto zoom_st = el::ui::UseState(1.0f);
  auto seen_src = el::ui::UseState(std::wstring{});
  if (cur != seen_src.peek()) {
    seen_src.set(cur);
    zoom_st.set(1.0f);
  }

  el::ui::DialogProps dp;
  dp.title = fname.empty() ? ctrl->tr(L"图片预览", L"Image Preview") : std::wstring_view(fname);
  dp.width = 760.f;
  dp.onClose = [lightbox_path]() mutable { lightbox_path.set({}); };
  el::ui::Dialog(
      dp,
      [&]() {
        if (cur.empty()) return;
        const float zoom = std::clamp(zoom_st.get(), 0.25f, 3.0f);
        el::ui::Stack(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(500.f)
                .background(pal.bg_subtle)
                .radius(12.f)
                .clipContent(),
            [&]() {
              el::ui::Box(
                  el::Mod().fillMaxSize().alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                  [&]() {
                    el::ui::Box(
                        el::Mod().fillMaxSize().scale(zoom, zoom).transformOrigin(0.5f, 0.5f),
                        [&]() {
                          el::ui::ImageProps ip;
                          ip.src = cur;
                          ip.fit = el::ui::ImageFit::Contain;
                          el::ui::Image(ip, el::Mod().fillMaxSize());
                        });
                  });

              // 底部居中浮动缩放工具栏（elcpp Stack 中 alignItems 控制水平、justifyContent 控制垂直）
              el::ui::Box(
                  el::Mod()
                      .fillMaxSize()
                      .padding(0.f, 0.f, 0.f, 14.f)
                      .alignItems(el::Align::Center)
                      .justifyContent(el::Justify::End),
                  [&]() {
                    el::ui::Row(
                        el::Mod()
                            .fixedHeight(34.f)
                            .padding(8.f, 0.f)
                            .gapSize(4.f)
                            .background(pal.bg_elevated)
                            .border(pal.border_card, 1.f)
                            .radius(999.f)
                            .alignItems(el::Align::Center),
                        [&]() {
                          renderSmallIconBtn(
                              26.f, [&]() { renderVecIcon(L"minus", 12.f, pal.text_secondary); },
                              [zoom_st]() mutable { zoom_st.set(std::max(0.25f, zoom_st.peek() - 0.25f)); },
                              false, 999.f);

                          renderHoverSurface(
                              el::LayoutKind::Row,
                              el::Mod().fixedHeight(24.f).padding(8.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                              el::Color(0u), pal.bg_hover, 999.f, el::Color(0u), 0.f,
                              [zoom_st](el::Event& ev) mutable {
                                if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                                zoom_st.set(1.0f);
                                ev.stop();
                                return true;
                              },
                              [&]() {
                                el::FontSpec zf = el::Tok::font(el::Tk::kFontMono);
                                zf.size = 12.f;
                                zf.weight = 500;
                                const std::wstring pct = std::to_wstring(static_cast<int>(zoom * 100.f + 0.5f)) + L"%";
                                el::ui::TextProps zp{pct, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                                zp.fontSpec = &zf;
                                el::ui::Text(zp);
                              });

                          renderSmallIconBtn(
                              26.f, [&]() { renderVecIcon(L"plus", 12.f, pal.text_secondary); },
                              [zoom_st]() mutable { zoom_st.set(std::min(3.0f, zoom_st.peek() + 0.25f)); },
                              false, 999.f);

                          el::ui::Box(el::Mod().fixedWidth(1.f).fixedHeight(14.f).background(pal.border_hairline));

                          renderDshTooltip(
                              ctrl->tr(L"使用系统应用打开", L"Open externally"),
                              el::Placement::AboveCenter,
                              [&]() {
                                renderSmallIconBtn(
                                    26.f, [&]() { renderDshIcon(DshIcon::ExternalLink, 13.f, pal.text_secondary); },
                                    [ctrl, cur]() { ctrl->openExternalPath(cur); }, false, 999.f);
                              },
                              {}, 350);
                        });
                  });
            });
      },
      !cur.empty());
}

void renderChatDropAndSelectionOverlays(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  // 1) 全视口文件拖入悬停蒙层（半透明背景 + 虚线卡片 + 数量与限制提示）
  const bool dragging_files = el::isFileDraggingOver();
  const int drag_count = el::fileDragCount();
  el::ui::Key(0xD5A1u, [&]() {
      auto latched_count = el::ui::UseState<int>(0);
      if (dragging_files && drag_count > 0) {
        latched_count.mutate() = drag_count;
      }
      const int shown_count = dragging_files ? drag_count : latched_count.peek();
      const el::Size win_sz = el::currentWindow() ? el::currentWindow()->size() : el::Size{1280.f, 840.f};
      el::OverlaySpec ov_spec;
      el::PresenceSpec dps;
      dps.enterMs = 160;
      dps.exitMs = 100;
      dps.enterCurve = el::Easing::EaseOut;
      const el::PresenceState dp = el::ui::UsePresence(dragging_files, dps);
      if (!dp.mounted) return;

      struct DropBackdropVisual : el::VisualBase {
        el::Color bg;
        float progress = 1.f;
      };
      auto drop_vis = std::make_shared<DropBackdropVisual>();
      // 外层节点已施加 .opacity(dp.progress)，此处底色保持恒定 0.76 alpha 避免二次平方衰减
      drop_vis->bg = pal.bg_canvas.withAlpha(0.76f);
      drop_vis->progress = dp.progress;

      ov_spec.z = 1200;
      ov_spec.placement = el::Placement::AtPoint;
      ov_spec.at = {0.f, 0.f};
      ov_spec.dismissOnOutsideClick = false;
      el::EmitSpec node;
      node.kind = el::ComponentKind::Box;
      node.layout = el::LayoutKind::Column;
      node.visual = drop_vis;
      node.draw = [](const void* vp, el::Canvas& cv) {
        const auto& v = *static_cast<const DropBackdropVisual*>(vp);
        cv.fillBackdropBlur(v.bounds, 0.f, 10.f * v.progress, 1.f, v.bg);
      };
      node.hitTestable = false;
      el::EmitOverlay(
          ov_spec, node,
          el::Mod()
              .fixedWidth(win_sz.w)
              .fixedHeight(win_sz.h)
              .opacity(dp.progress)
              .alignItems(el::Align::Center)
              .justifyContent(el::Justify::Center),
          [&]() {
            const auto& drop_lin = ctrl->activeSubagentLineage();
            const bool drop_refused =
                (drop_lin.is_subagent && !drop_lin.continuable) ||
                (ctrl->isSessionBlank() && ctrl->activeWorkspacePath().empty());
            el::ui::Column(
                el::Mod()
                    .fixedWidth(360.f)
                    .padding(28.f, 26.f)
                    .gapSize(10.f)
                    .background(pal.bg_elevated)
                    .border(drop_refused ? pal.warning : pal.accent, 1.5f)
                    .radius(20.f)
                    .alignItems(el::Align::Center),
                [&]() {
                  el::ui::Box(
                      el::Mod()
                          .fixedWidth(44.f)
                          .fixedHeight(44.f)
                          .radius(12.f)
                          .background(drop_refused ? pal.warning.withAlpha(0.14f) : pal.bg_preview_badge)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center),
                      [&]() {
                        renderDshIcon(drop_refused ? DshIcon::InfoCircle : DshIcon::FolderPlus,
                                      22.f, drop_refused ? pal.warning : pal.accent);
                      });

                  el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                  tf.size = 15.f;
                  tf.weight = 600;
                  const std::wstring title =
                      drop_refused
                          ? std::wstring(ctrl->tr(L"当前视图不可拖入附件", L"Cannot drop files here"))
                          : (shown_count > 1
                                 ? (ctrl->isEnglish()
                                        ? (L"Drop " + std::to_wstring(shown_count) + L" files to attach")
                                        : (L"松手添加 " + std::to_wstring(shown_count) + L" 个附件"))
                                 : std::wstring(ctrl->tr(L"松手添加为消息附件", L"Drop file to attach")));
                  el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  tp.fontSpec = &tf;
                  el::ui::Text(tp);

                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = 12.f;
                  el::ui::TextProps sp{
                      drop_refused
                          ? ctrl->tr(L"请先选择工作区或返回可写主会话后再拖入文件",
                                     L"Select a workspace or return to a writable session first")
                          : ctrl->tr(L"图片支持最多 10 张（单张 ≤ 20 MB，总计 ≤ 40 MB），文件将自动转为 @路径引用",
                                     L"Up to 10 images (20 MB each, 40 MB total); files become @path references"),
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  sp.fontSpec = &sf;
                  el::ui::Text(sp);
                });
          });
    });

  // 2) 划词浮动引用工具栏：仅当选区落在可引用块且含已落定正文时展示
  const auto& lin = ctrl->activeSubagentLineage();
  const bool can_quote_selection =
      ctrl->activePage() == MainPage::Chat &&
      ctrl->activeConversationTab() == ConversationTab::Chat &&
      !ctrl->isSessionBlank() &&
      (!lin.is_subagent || lin.continuable);
  const el::TextSelectionInfo sel = el::textSelectionInfo();
  if (can_quote_selection && !dragging_files) {
    const ChatRuntimeQuoteCandidate quote = resolveChatQuoteCandidate(sel);
    if (quote.valid && quote.has_settled_content && !quote.markdown.empty()) {
      const el::Rect anchor = quote.bounds;
      el::ui::Key(0xD5A2u, [&]() {
        const el::Size win_sz = el::currentWindow() ? el::currentWindow()->size() : el::Size{1280.f, 840.f};
        constexpr float kBarH = 34.f;
        const bool can_side_from_sel =
            ctrl->isSidechatEnabled() &&
            !ctrl->activeSessionId().empty() && !lin.is_subagent &&
            ctrl->activeSessionOrigin() != "side";
        const float est_w = can_side_from_sel ? (ctrl->isEnglish() ? 228.f : 212.f)
                                              : (ctrl->isEnglish() ? 136.f : 126.f);
        const float cx = anchor.x + anchor.w * 0.5f - est_w * 0.5f;
        const float x = std::clamp(cx, 12.f, std::max(12.f, win_sz.w - est_w - 12.f));
        const float y_above = anchor.y - kBarH - 8.f;
        // 避让顶栏与底部输入区，选区靠上时自动翻至选区下方
        const float max_y = std::max(120.f, win_sz.h - 160.f - kBarH);
        const float y = (y_above >= 120.f) ? std::min(max_y, y_above) : std::min(max_y, anchor.y + anchor.h + 8.f);

        el::OverlaySpec ov_spec;
        ov_spec.z = 1150;
        ov_spec.placement = el::Placement::AtPoint;
        ov_spec.at = {x, y};
        ov_spec.dismissOnOutsideClick = false;
        el::EmitSpec node;
        node.kind = el::ComponentKind::Box;
        node.layout = el::LayoutKind::Row;
        el::EmitOverlay(
            ov_spec, node,
            el::Mod()
                .fixedHeight(kBarH)
                .padding(6.f, 0.f)
                .gapSize(4.f)
                .background(pal.bg_elevated)
                .border(pal.border_card, 1.f)
                .radius(999.f)
                .alignItems(el::Align::Center),
            [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 999.f, el::Color(0u), 0.f,
                  [ctrl, quoted = quote.markdown](el::Event& ev) {
                    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                    ctrl->quoteTextToComposer(quoted);
                    el::clearAllSelections();
                    clearChatMarkdownSelection();
                    clearChatRichTextSelection();
                    ev.stop();
                    return true;
                  },
                  [&]() {
                    renderDshIcon(DshIcon::QueueChat, 12.5f, pal.accent);
                    el::FontSpec qf = el::Tok::font(el::Tk::kFontBase);
                    qf.size = 12.f;
                    qf.weight = 500;
                    el::ui::TextProps qp{ctrl->tr(L"引用", L"Quote"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    qp.fontSpec = &qf;
                    el::ui::Text(qp);
                  });

              if (can_side_from_sel) {
                el::ui::Box(el::Mod().fixedWidth(1.f).fixedHeight(14.f).background(pal.border_hairline));
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 999.f, el::Color(0u), 0.f,
                    [ctrl, quoted = quote.markdown](el::Event& ev) {
                      if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                      std::string formatted = utf::wideToUtf8(formatQuoteBlock(quoted));
                      el::clearAllSelections();
                      clearChatMarkdownSelection();
                      clearChatRichTextSelection();
                      ctrl->forkSideSession(std::move(formatted));
                      ev.stop();
                      return true;
                    },
                    [&]() {
                      renderDshIcon(DshIcon::SplitColumns, 12.5f, pal.text_secondary);
                      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                      sf.size = 12.f;
                      sf.weight = 500;
                      el::ui::TextProps sp{ctrl->tr(L"侧边对话", L"Side chat"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      sp.fontSpec = &sf;
                      el::ui::Text(sp);
                    });
              }

              el::ui::Box(el::Mod().fixedWidth(1.f).fixedHeight(14.f).background(pal.border_hairline));

              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 999.f, el::Color(0u), 0.f,
                  [ctrl, txt = quote.markdown](el::Event& ev) {
                    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                    ctrl->copyToClipboard(txt);
                    el::clearAllSelections();
                    clearChatMarkdownSelection();
                    clearChatRichTextSelection();
                    ctrl->showSidebarToast(std::wstring(ctrl->tr(L"已复制为 Markdown", L"Copied as Markdown")),
                                           ToastTone::Success);
                    ev.stop();
                    return true;
                  },
                  [&]() {
                    renderDshIcon(DshIcon::Copy, 12.5f, pal.text_secondary);
                    el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                    cf.size = 12.f;
                    el::ui::TextProps cp{ctrl->tr(L"复制", L"Copy"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    cp.fontSpec = &cf;
                    el::ui::Text(cp);
                  });
            });
      });
    }
  }
}

}  // namespace dsh::ui
