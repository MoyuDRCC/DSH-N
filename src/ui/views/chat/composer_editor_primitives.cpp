// 输入框共享无状态编辑基元（附件轨、Mention 富文本编辑器、+ 面板候选、统一斜杠点选与毛玻璃浮层表面）
#include "ui/views/chat/composer_view.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/chat/composer_candidate_refresh.h"
#include "ui/views/chat/composer_inline_refs.h"
#include "ui/views/chat/composer_prompts_view.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

void emitPrimText(std::wstring_view text, float size, el::TokenId col,
                  int weight = 400, bool one_line = false, el::Modifier mod = {}, bool mono = false) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.weight = weight;
  el::ui::TextProps tp{text, ftok, col};
  tp.fontSpec = &f;
  if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

bool isLeadingBeforeCaret(std::wstring_view draft, int caret) noexcept {
  const size_t prefix_len =
      (caret >= 0 && static_cast<size_t>(caret) <= draft.size()) ? static_cast<size_t>(caret) : draft.size();
  return draft.substr(0, prefix_len).find_first_not_of(L" \t\r\n") == std::wstring_view::npos;
}

// 附件卡片右上角 200ms 节点级零重组悬停平滑显现删除钮（图片与文件卡共用）
void renderAttachmentRemoveBtn(std::function<void()> on_remove, bool visible,
                               float pad, el::Color bg_rest, el::Color bg_hover, el::Color border_col,
                               float border_w, el::Color icon_col) {
  el::EmitSpec wrap;
  wrap.kind = el::ComponentKind::Box;
  wrap.layout = el::LayoutKind::Stack;
  wrap.hitTestable = false;
  wrap.inert = !visible;
  wrap.transition.mask = el::kTransOpacity;
  wrap.transition.durationMs = 200;
  wrap.transition.curve = el::Easing::EaseInOut;
  el::Emit(
      wrap,
      el::Mod()
          .fillMaxSize()
          .opacity(visible ? 1.f : 0.f)
          .padding(pad)
          .alignItems(el::Align::Start)
          .justifyContent(el::Justify::End),
      [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fixedWidth(18.f).fixedHeight(18.f)
                .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                .cursorShape(el::CursorShape::Hand),
            bg_rest, bg_hover, 999.f, border_col, border_w,
            [on_remove = std::move(on_remove)](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                if (on_remove) on_remove();
                ev.stop();
                return true;
              }
              return false;
            },
            [&]() { renderVecIcon(L"close", 9.5f, icon_col); });
      });
}

// 格式化附件文件大小（B / KB / MB）
std::wstring formatAttachmentSize(const std::filesystem::path& p) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(p, ec);
  if (ec) return {};
  wchar_t buf[32]{};
  if (sz < 1024ull) {
    std::swprintf(buf, 32, L"%llu B", static_cast<unsigned long long>(sz));
  } else if (sz < 1024ull * 1024ull) {
    std::swprintf(buf, 32, L"%.1f KB", static_cast<double>(sz) / 1024.0);
  } else {
    std::swprintf(buf, 32, L"%.1f MB", static_cast<double>(sz) / (1024.0 * 1024.0));
  }
  return buf;
}

// 缓存行内引用扫描结果：草稿、会话、强调色、工作区与语种均未变化时 O(1) 复用
struct InlineRefCache {
  std::wstring draft;
  std::string session_id;
  bool is_main_composer = false;
  el::Color accent{0u};
  std::wstring workspace;
  std::string lang;
  std::vector<el::ui::InputChipSpan> spans;
};

}  // namespace

std::shared_ptr<MenuPopoverSurfaceVisual> makeMenuPopoverSurfaceVisual(const DshPalette& pal, bool dark) {
  const el::TokenId surface_tok = el::Theme::current().find("menu.surface.fill");
  const el::TokenId blur_tok = el::Theme::current().find("menu.backdrop.blur");
  auto surf = std::make_shared<MenuPopoverSurfaceVisual>();
  surf->bg = (surface_tok != el::kInvalidToken) ? el::Tok::color(surface_tok) : pal.bg_elevated;
  surf->border = pal.border_l1;
  surf->shadow_near = dark ? el::Color(0x28000000u) : el::Color(0x10000000u);
  surf->shadow_far = dark ? el::Color(0x38000000u) : el::Color(0x14000000u);
  surf->radius = 16.f;
  surf->blur_sigma = (blur_tok != el::kInvalidToken) ? el::Tok::number(blur_tok) : 16.f;
  return surf;
}

void drawMenuPopoverSurface(const void* raw, el::Canvas& c) {
  const auto& v = *static_cast<const MenuPopoverSurfaceVisual*>(raw);
  c.drawShadow(v.bounds, v.radius, 24.f, 0.f, 6.f, v.shadow_far);
  c.drawShadow(v.bounds, v.radius, 12.f, 0.f, 2.f, v.shadow_near);
  if (v.blur_sigma > 0.5f) {
    c.fillBackdropBlur(v.bounds, v.radius, v.blur_sigma, 1.5f, v.bg);
  } else {
    c.fillRoundRect(v.bounds, v.radius, v.bg);
  }
  c.strokeRoundRect(v.bounds, v.radius, v.border, 0.5f);
}

std::vector<el::ui::MentionItem> buildComposerAddMenuItems(
    const std::shared_ptr<AppController>& ctrl,
    const ComposerBinding& binding) {
  // 按光标前文本 draft[0..caret] 判定 leading（仅空白时全显，光标前已有正文时隐藏 leading_only 项）
  const std::wstring draft = binding.get_draft ? binding.get_draft() : std::wstring{};
  const int caret = binding.get_caret_pos ? binding.get_caret_pos() : -1;
  const bool leading = isLeadingBeforeCaret(draft, caret);

  auto eqCi = [](std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
  };
  std::vector<el::ui::MentionItem> out;
  for (const auto& sc : ctrl->listComposerSlashCommandsForSession(binding.target_session_id,
                                                                  binding.is_main_composer)) {
    if (sc.leading_only && !leading) continue;
    el::ui::MentionItem it;
    it.key = L"cmd:" + sc.name;
    it.value = sc.name;
    it.label = sc.label.empty() ? sc.name : sc.label;
    if (!eqCi(it.label, sc.name)) it.alias = sc.name;
    it.description = sc.description;
    it.section = sc.section;
    it.icon = sc.icon;
    out.push_back(std::move(it));
  }
  return out;
}

bool executeComposerSlashPick(const std::shared_ptr<AppController>& ctrl,
                              const ComposerBinding& binding,
                              const el::ui::MentionItem& item,
                              bool from_add_menu,
                              size_t trig_pos,
                              size_t query_end,
                              el::State<uint64_t> focus_seq) {
  const std::wstring_view name = item.value;
  if (name == L"file") {
    if (!from_add_menu && binding.consume_range) (void)binding.consume_range(trig_pos, query_end);
    if (binding.pick_attachments) binding.pick_attachments();
    return true;
  }
  if (name == L"goal") {
    if (!from_add_menu) return false;
    const std::wstring cur = binding.get_draft ? binding.get_draft() : std::wstring{};
    if (binding.set_draft) binding.set_draft(cur.empty() ? L"/goal " : (L"/goal " + cur));
    focus_seq.set(focus_seq.peek() + 1u);
    return true;
  }
  // /model 与 /permission 在对应会话输入框卡片正上方弹出二级搜索浮层，确认后再消费触发片段
  if (name == L"model" || name == L"permission") {
    ctrl->openComposerCommandPopup(
        name == L"model" ? ComposerCommandPopup::Model : ComposerCommandPopup::Permission,
        from_add_menu ? std::wstring::npos : trig_pos,
        from_add_menu ? 0 : query_end,
        binding.target_session_id,
        binding.is_main_composer);
    return true;
  }
  const bool is_immediate_cmd =
      (name == L"compact" || name == L"plan" || name == L"export" || name == L"feedback" ||
       (binding.is_main_composer && (name == L"timeline" || (name == L"side" && ctrl->isSidechatEnabled()))));
  if (is_immediate_cmd) {
    if (!from_add_menu && binding.consume_range) (void)binding.consume_range(trig_pos, query_end);
    (void)ctrl->tryExecuteBareSlashCommandForSession(binding.target_session_id, name, binding.is_main_composer);
    return true;
  }
  if (from_add_menu) {
    const std::wstring prefix = L"/" + std::wstring(name) + L" ";
    const std::wstring cur = binding.get_draft ? binding.get_draft() : std::wstring{};
    if (binding.set_draft) binding.set_draft(cur.empty() ? prefix : (prefix + cur));
    focus_seq.set(focus_seq.peek() + 1u);
    return true;
  }
  return false;
}

void renderPlanModeActivePill(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              std::function<void()> on_exit) {
  el::ui::Key(0xD530u, [&]() {
    auto plan_hover = el::ui::UseState(false);
    renderDshTooltip(
        ctrl->tr(L"点击退出 Plan 模式", L"Click to exit Plan mode"),
        el::Placement::AboveCenter,
        [&]() {
          const el::Color pill_bg =
              plan_hover.get() ? pal.bg_preview_badge.mix(pal.accent, 0.06f) : pal.bg_preview_badge;
          el::ui::Row(
              el::Mod().fixedHeight(28.f).background(pill_bg).radius(6.f).padding(8.f, 0.f).gapSize(4.f)
                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              [on_exit = std::move(on_exit), plan_hover](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerEnter) { plan_hover.set(true); return false; }
                if (ev.type == el::EventType::PointerLeave) { plan_hover.set(false); return false; }
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  if (on_exit) on_exit();
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                renderDshIcon(plan_hover.get() ? DshIcon::CloseCircle : DshIcon::PlanOutline,
                              14.f, pal.accent);
                emitPrimText(ctrl->tr(L"Plan", L"Plan"), 13.f, el::Tk::kColorPrimary, 500);
              });
        },
        {}, 450);
  });
}

void renderComposerAttachmentRail(const DshPalette& pal,
                                  const ComposerBinding& binding,
                                  float avail_width,
                                  el::State<std::wstring> lightbox_path) {
  const auto atts = binding.get_attachments ? binding.get_attachments() : std::vector<std::wstring>{};
  if (atts.empty()) return;

  el::ui::Key(0xD529u, [&]() {
    auto rail_off = el::ui::UseState<float>(0.f);
    auto prev_att_cnt = el::ui::UseState<size_t>(0u);
    float est_total_w = 0.f;
    for (const auto& p : atts) est_total_w += (AppController::isSupportedVisionImagePath(p) ? 72.f : 248.f);
    const float max_rail_off = std::max(0.f, est_total_w - std::max(140.f, avail_width - 48.f));
    if (atts.size() > prev_att_cnt.peek()) {
      rail_off.mutate() = max_rail_off;
    } else if (rail_off.peek() > max_rail_off) {
      rail_off.mutate() = max_rail_off;
    }
    prev_att_cnt.mutate() = atts.size();
    const bool has_overflow = (max_rail_off > 4.f);

    el::ui::Row(
        el::Mod().fillMaxWidth().fixedHeight(70.f).gapSize(4.f).alignItems(el::Align::Center),
        [rail_off, max_rail_off](el::Event& ev) mutable {
          if (ev.type == el::EventType::Wheel && max_rail_off > 4.f) {
            const float d = (std::abs(ev.wheelX) > 0.01f) ? (ev.wheelX * 48.f) : (-ev.wheel * 48.f);
            rail_off.set(std::clamp(rail_off.peek() + d, 0.f, max_rail_off));
            ev.stop();
            return true;
          }
          return false;
        },
        [&]() {
          el::ui::Key(0xD5291u, [&]() {
            if (has_overflow && rail_off.get() > 1.f) {
              renderSmallIconBtn(
                  24.f, [&]() { renderDshIcon(DshIcon::ChevronLeft, 13.f, pal.text_secondary); },
                  [rail_off]() mutable { rail_off.set(std::max(0.f, rail_off.peek() - 180.f)); });
            }
          });
          el::ui::ScrollProps asp;
          asp.axis = el::Orientation::Horizontal;
          asp.showBar = false;
          asp.offset = rail_off.get();
          asp.onScroll = [rail_off, max_rail_off](float v) mutable {
            rail_off.set(std::clamp(v, 0.f, max_rail_off));
          };
          el::ui::Scroll(asp, el::Mod().growWeight(1.f).fixedHeight(70.f).padding(4.f, 2.f, 4.f, 0.f), [&]() {
            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              for (size_t i = 0; i < atts.size(); ++i) {
                el::ui::Key(std::hash<std::wstring>{}(atts[i]) ^ 0xD540u, [&]() {
                  auto item_hover = el::ui::UseState(false);
                  const std::wstring& full_p = atts[i];
                  std::filesystem::path p(full_p);
                  const std::wstring fname = p.filename().wstring();
                  auto remove_cb = [rm = binding.remove_attachment, i]() {
                    if (rm) rm(i);
                  };
                  if (AppController::isSupportedVisionImagePath(full_p)) {
                    el::ui::Stack(
                        el::Mod().fixedWidth(64.f).fixedHeight(64.f).radius(20.f).border(pal.border_hairline, 1.f)
                            .background(pal.bg_subtle).clipContent().cursorShape(el::CursorShape::Hand),
                        [item_hover, lightbox_path, full_p](el::Event& ev) mutable {
                          if (ev.type == el::EventType::PointerEnter) { item_hover.set(true); return false; }
                          if (ev.type == el::EventType::PointerLeave) { item_hover.set(false); return false; }
                          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                            lightbox_path.set(full_p);
                            ev.stop();
                            return true;
                          }
                          return false;
                        },
                        [&]() {
                          el::ui::ImageProps ip; ip.src = full_p; ip.fit = el::ui::ImageFit::Cover;
                          el::ui::Image(ip, el::Mod().fillMaxSize());
                          renderAttachmentRemoveBtn(std::move(remove_cb), item_hover.get(), 4.f,
                                                    el::Color(0xB8000000u), el::Color(0xE8000000u),
                                                    el::Color(0u), 0.f, el::Color(0xFFFFFFFFu));
                        });
                  } else {
                    std::wstring ext = p.extension().wstring();
                    if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
                    for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towupper(ch));
                    const std::wstring fsz = formatAttachmentSize(p);
                    std::wstring sub = ext;
                    if (!fsz.empty()) sub += (sub.empty() ? L"" : L" · ") + fsz;

                    el::ui::Stack(
                        el::Mod().fixedWidth(240.f).fixedHeight(64.f).radius(16.f)
                            .border(pal.border_hairline, 1.f).background(pal.bg_subtle),
                        [item_hover](el::Event& ev) mutable {
                          if (ev.type == el::EventType::PointerEnter) { item_hover.set(true); return false; }
                          if (ev.type == el::EventType::PointerLeave) { item_hover.set(false); return false; }
                          return false;
                        },
                        [&]() {
                          el::ui::Row(el::Mod().fillMaxSize().padding(12.f, 0.f).gapSize(10.f).alignItems(el::Align::Center), [&]() {
                            renderFileTypeBadge(fname, 28.f);
                            el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                              emitPrimText(fname, 13.f, el::Tk::kColorTextPrimary, 500, true, el::Mod().fillMaxWidth());
                              if (!sub.empty()) emitPrimText(sub, 11.5f, el::Tk::kColorTextPlaceholder, 400, true, el::Mod().fillMaxWidth());
                            });
                          });
                          renderAttachmentRemoveBtn(std::move(remove_cb), item_hover.get(), 6.f,
                                                    pal.bg_elevated, pal.bg_hover,
                                                    pal.border_hairline, 1.f, pal.text_secondary);
                        });
                  }
                });
              }
            });
          });
          el::ui::Key(0xD5292u, [&]() {
            if (has_overflow && rail_off.get() < max_rail_off - 1.f) {
              renderSmallIconBtn(
                  24.f, [&]() { renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_secondary); },
                  [rail_off, max_rail_off]() mutable {
                    rail_off.set(std::min(max_rail_off, rail_off.peek() + 180.f));
                  });
            }
          });
        });
  });
}

void renderComposerMentionEditor(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 const ComposerBinding& binding,
                                 el::NodeRef card_anchor,
                                 el::State<uint64_t> focus_seq,
                                 el::State<bool> add_menu_open,
                                 el::State<int> add_menu_active,
                                 el::State<float> add_menu_scroll,
                                 const std::vector<el::ui::MentionItem>& add_menu_items,
                                 std::function<void(const el::ui::MentionItem&)> on_exec_add_item,
                                 std::wstring_view placeholder,
                                 int min_lines,
                                 int max_lines,
                                 float min_height,
                                 el::EventFn extra_keydown,
                                 uint64_t move_caret_end_seq,
                                 uint64_t set_caret_seq,
                                 int set_caret_pos,
                                 std::function<void(int caret, int len)> on_caret_extra,
                                 std::function<void()> on_draft_edited) {
  el::ui::Key(0xD52Au, [&]() {
    auto edit_cmd_req = el::ui::UseState<el::ui::InputCommandRequest>({});
    auto edit_state = el::ui::UseState<el::ui::InputEditState>({});
    auto was_leading = el::ui::UseState<bool>(true);
    auto candidate_refresh = el::ui::UseState<ComposerCandidateRefreshState>({});
    const ComposerCandidateRefreshState candidate_refresh_snapshot = candidate_refresh.get();
    el::ui::UseEffectCleanup(0xD52A0u ^ std::hash<std::string>{}(binding.target_session_id),
                             [candidate_refresh]() {
                               return [candidate_refresh]() {
                                 if (!candidate_refresh.valid()) return;
                                 ComposerCandidateRefreshState cur = candidate_refresh.peek();
                                 if (!cur.open) return;
                                 closeComposerCandidateMenu(cur);
                                 candidate_refresh.mutate() = cur;
                               };
                             });
    const bool dark = ctrl->isDarkTheme();
    const std::wstring draft_val = binding.get_draft ? binding.get_draft() : std::wstring{};
    {
      const int cur_caret = binding.get_caret_pos ? binding.get_caret_pos() : -1;
      was_leading.mutate() = isLeadingBeforeCaret(draft_val, cur_caret);
    }

    el::ui::MentionProps mp;
    mp.value = draft_val;
    mp.noMatchText = L"";
    mp.placeholder = placeholder;
    mp.multiline = true;
    mp.readonly = binding.readonly;
    mp.minLines = min_lines;
    mp.maxLines = max_lines;
    mp.prefixes = L"@/";
    mp.whole = false;
    mp.placeholderColor = dark ? el::Color(0xFF81858Cu) : el::Color(0xFFADB2B8u);
    const float body_fs = static_cast<float>(ctrl->textFontSizePx());
    // 配合卡片 8px 水平内边距得到 14px 文本左边距
    mp.padX = 6.f;
    mp.minHeight = min_height;
    mp.fontSize = body_fs;
    mp.lineHeight = 24.f + (body_fs - 14.f);
    // 对齐上游输入区：内容上内边距 4，最小高度 36（单行 24；多行按 行数×24+4 增长，底部留白由 minHeight 提供）
    mp.contentPadTop = 4.f;
    mp.contentPadBottom = 0.f;
    mp.moveCaretToEndSeq = move_caret_end_seq;
    mp.setCaretSeq = set_caret_seq;
    mp.setCaretPos = set_caret_pos;
    mp.focusRequestSeq = focus_seq.get();
    mp.suggestionsRevision = candidate_refresh_snapshot.revision;
    // 光标移动跨过行首空白边界且 "+" 面板处于打开态时实时触发重组刷新 leading_only 项
    mp.onCaretChange = [set_caret = binding.set_caret_pos, get_draft = binding.get_draft,
                        add_menu_open, was_leading, on_caret_extra](int caret, int len) mutable {
      if (set_caret) set_caret(caret);
      if (on_caret_extra) on_caret_extra(caret, len);
      const std::wstring cur = get_draft ? get_draft() : std::wstring{};
      const bool now_leading = isLeadingBeforeCaret(cur, caret);
      const bool prev_leading = was_leading.peek();
      was_leading.mutate() = now_leading;
      if (add_menu_open.peek() && now_leading != prev_leading) {
        el::requestCompose();
      }
    };
    mp.onEditStateChange = [edit_state](const el::ui::InputEditState& next) mutable {
      const auto cur = edit_state.peek();
      if (cur.hasSelection != next.hasSelection || cur.canUndo != next.canUndo ||
          cur.canRedo != next.canRedo) {
        edit_state.set(next);
      }
    };
    mp.querySuggestions = [ctrl, target_sid = binding.target_session_id,
                           is_main = binding.is_main_composer](
                              std::wstring_view q, wchar_t prefix, bool leading) {
      return ctrl->queryComposerSuggestionsForSession(target_sid, q, prefix, leading, is_main);
    };
    mp.onSearch = [candidate_refresh](std::wstring_view, wchar_t) {
      if (!candidate_refresh.valid()) return;
      ComposerCandidateRefreshState cur = candidate_refresh.peek();
      if (!cur.open) return;
      const uint64_t gen = noteComposerCandidateQuery(cur);
      candidate_refresh.set(cur);
      armComposerCandidateRefresh(candidate_refresh, gen);
    };
    mp.onMenuOpenChange = [candidate_refresh](bool open) {
      if (!candidate_refresh.valid()) return;
      ComposerCandidateRefreshState cur = candidate_refresh.peek();
      const uint64_t gen = open ? openComposerCandidateMenu(cur) : closeComposerCandidateMenu(cur);
      candidate_refresh.set(cur);
      if (open) armComposerCandidateRefresh(candidate_refresh, gen);
    };
    mp.labelSlot = [pal](const el::ui::MentionItem& item, bool active) {
      renderComposerTriggerRow(item, active, pal);
    };
    // @ 目录按 Tab 就地钻取进入子目录
    mp.onTabDrillDown = [](const el::ui::MentionItem& item, wchar_t prefix,
                           size_t, size_t) -> std::optional<std::wstring> {
      const bool is_dir = (item.icon == L"folder") || item.key.starts_with(L"dir:");
      if (prefix != L'@' || !is_dir) return std::nullopt;
      std::wstring dir = item.label.empty() ? item.value : item.label;
      if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"') {
        dir = dir.substr(1, dir.size() - 2);
      }
      if (dir.empty()) return std::nullopt;
      if (dir.back() != L'/') dir.push_back(L'/');
      return dir;
    };
    // @ 子目录面包屑导航头
    mp.headerSlot = [ctrl, pal](wchar_t prefix, std::wstring_view query,
                                const std::function<void(std::wstring_view)>& replaceQuery) {
      if (prefix != L'@') return;
      const size_t slash = query.rfind(L'/');
      if (slash == std::wstring_view::npos) return;
      const std::wstring dir_prefix(query.substr(0, slash + 1));
      el::ui::Row(
          el::Mod().fillMaxWidth().padding(8.f, 4.f).gapSize(4.f).alignItems(el::Align::Center).wrapItems(true),
          [&]() {
            auto renderCrumb = [&](std::wstring lbl, std::wstring target_prefix) {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(20.f).padding(5.f, 0.f).alignItems(el::Align::Center)
                      .cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                  el::ui::makeClickHandler([replaceQuery, target_prefix]() {
                    if (replaceQuery) replaceQuery(target_prefix);
                  }),
                  [&]() {
                    el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                    cf.size = 11.5f;
                    cf.weight = 500;
                    el::ui::TextProps cp{lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                    cp.fontSpec = &cf;
                    el::ui::Text(cp);
                  });
            };
            renderCrumb(std::wstring(ctrl->tr(L"根目录", L"Root")), L"");
            std::wstring acc;
            size_t start = 0;
            while (start < dir_prefix.size()) {
              const size_t next_s = dir_prefix.find(L'/', start);
              if (next_s == std::wstring::npos) break;
              const std::wstring seg = dir_prefix.substr(start, next_s - start);
              acc += seg + L"/";
              el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
              sf.size = 11.f;
              el::ui::TextProps sp{L"/", el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              sp.fontSpec = &sf;
              el::ui::Text(sp);
              renderCrumb(seg, acc);
              start = next_s + 1;
            }
          });
      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
    };
    mp.onPickOverride = [on_pick = binding.on_pick_slash_command](
                            const el::ui::MentionItem& item, wchar_t prefix,
                            size_t trigPos, size_t queryEnd) -> bool {
      if (prefix != L'/' || !item.key.starts_with(L"cmd:")) return false;
      return on_pick ? on_pick(item, trigPos, queryEnd) : false;
    };
    mp.onChange = [set_draft = binding.set_draft, add_menu_open, on_draft_edited](std::wstring v) mutable {
      if (add_menu_open.peek()) add_menu_open.set(false);
      if (on_draft_edited) on_draft_edited();
      if (set_draft) set_draft(std::move(v));
    };
    mp.anchorAtCaret = false;
    mp.anchorRef = card_anchor;
    mp.matchAnchorWidth = true;
    mp.placement = el::Placement::AboveStart;
    mp.dropdownMargin = 4.f;
    mp.dropdownRadius = 16.f;
    mp.dropdownMaxHeight = 400.f;
    mp.dropdownTopMargin = 84.f;
    mp.rowHeight = 34.f;
    mp.keepPrimaryOnActive = true;
    mp.borderless = true;
    mp.transparent = true;
    mp.focusRing = false;
    mp.autosize = true;
    mp.undoLimit = 100;

    // 仅对真实词表 /指令|/技能 与合法 @path/@session:<id> 做无边框蓝字高亮（按目标会话工作区与词表隔离缓存）
    auto& ref_cache = el::ui::UseMemo<InlineRefCache>(0xD52Eu, [] { return InlineRefCache{}; });
    const std::wstring cur_ws = ctrl->workspacePathForSession(binding.target_session_id);
    const std::string& cur_lang = ctrl->config().language;
    if (ref_cache.draft != draft_val || ref_cache.session_id != binding.target_session_id ||
        ref_cache.is_main_composer != binding.is_main_composer || ref_cache.accent != pal.accent ||
        ref_cache.workspace != cur_ws || ref_cache.lang != cur_lang) {
      ref_cache.draft = draft_val;
      ref_cache.session_id = binding.target_session_id;
      ref_cache.is_main_composer = binding.is_main_composer;
      ref_cache.accent = pal.accent;
      ref_cache.workspace = cur_ws;
      ref_cache.lang = cur_lang;
      ref_cache.spans.clear();
      if (draft_val.find(L'/') != std::wstring::npos || draft_val.find(L'@') != std::wstring::npos) {
        std::unordered_set<std::wstring> slash_lexicon;
        if (draft_val.find(L'/') != std::wstring::npos) {
          for (const auto& sc : ctrl->listComposerSlashCommandsForSession(binding.target_session_id,
                                                                          binding.is_main_composer)) {
            if (!sc.name.empty()) slash_lexicon.insert(toLowerWideRef(sc.name));
            if (!sc.label.empty()) slash_lexicon.insert(toLowerWideRef(sc.label));
          }
          for (const auto& sk : ctrl->listComposerSkillsForSession(binding.target_session_id)) {
            if (!sk.name.empty()) slash_lexicon.insert(toLowerWideRef(sk.name));
          }
        }
        ref_cache.spans = scanComposerInlineRefs(draft_val, slash_lexicon, pal.accent);
      }
    }
    mp.chips = ref_cache.spans.empty() ? nullptr : &ref_cache.spans;
    mp.onChipClick = [ctrl, target_sid = binding.target_session_id](int, std::wstring_view chip) {
      if (chip.starts_with(L"@session:")) {
        ctrl->selectSession(utf::wideToUtf8(chip.substr(9)));
      } else if (!chip.empty() && chip.front() == L'@') {
        std::wstring p(chip.substr(1));
        if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"') p = p.substr(1, p.size() - 2);
        const std::wstring target_ws = ctrl->workspacePathForSession(target_sid);
        if (!target_ws.empty() && !target_ws.starts_with(L"ssh://")) {
          const std::filesystem::path fs_p(p);
          if (fs_p.is_relative()) {
            p = (std::filesystem::path(target_ws) / fs_p).lexically_normal().wstring();
          }
        }
        ctrl->openWorkspaceFileInDock(p);
      } else if (chip.size() > 1 && chip.front() == L'/') {
        ctrl->openSkillInDock(chip.substr(1));
      }
    };
    mp.onPasteImage = [cb = binding.handle_paste_image](const el::ClipboardImage& img) {
      return cb ? cb(img) : false;
    };
    mp.onPasteFiles = [cb = binding.handle_paste_files](const std::vector<std::wstring>& files) {
      return cb ? cb(files) : false;
    };
    mp.commandRequest = edit_cmd_req.get();
    mp.onDropFiles = [cb = binding.add_dropped_files](const std::vector<std::wstring>& files) {
      if (cb) cb(files);
    };
    mp.onKeyDown = [add_menu_open, add_menu_active, add_menu_scroll, add_menu_items,
                    on_exec_add_item, extra_keydown, on_submit = binding.on_submit](el::Event& e) mutable -> bool {
      if (e.type != el::EventType::KeyDown) return false;
      // "+" 全宽指令菜单打开时优先由组合框键盘处理 Esc / ↑ / ↓ / Enter / Tab
      if (add_menu_open.peek()) {
        if (e.vk == el::Key::kEscape) {
          add_menu_open.set(false);
          e.stop();
          return true;
        }
        const int cnt = static_cast<int>(add_menu_items.size());
        if ((e.vk == el::Key::kUp || e.vk == el::Key::kDown) && cnt > 0) {
          const int dir = (e.vk == el::Key::kDown) ? 1 : -1;
          const int cur = std::clamp(add_menu_active.peek(), 0, cnt - 1);
          const int next = (cur + dir + cnt) % cnt;
          add_menu_active.set(next);
          float top = 0.f;
          for (int i = 0; i < next; ++i) {
            const bool ns = !add_menu_items[static_cast<size_t>(i)].section.empty() &&
                            (i == 0 || add_menu_items[static_cast<size_t>(i)].section !=
                                           add_menu_items[static_cast<size_t>(i - 1)].section);
            if (ns) top += 23.f + (i > 0 ? 3.f : 0.f);
            top += 34.f;
          }
          const bool ns_next = !add_menu_items[static_cast<size_t>(next)].section.empty() &&
                               (next == 0 || add_menu_items[static_cast<size_t>(next)].section !=
                                                 add_menu_items[static_cast<size_t>(next - 1)].section);
          if (ns_next) top += 23.f + (next > 0 ? 3.f : 0.f);
          float off = add_menu_scroll.peek();
          if (top < off) off = top;
          else if (top + 34.f > off + 392.f) off = top + 34.f - 392.f;
          add_menu_scroll.set(std::max(0.f, off));
          e.stop();
          return true;
        }
        if ((e.vk == el::Key::kEnter || e.vk == el::Key::kTab) && cnt > 0) {
          const int idx = std::clamp(add_menu_active.peek(), 0, cnt - 1);
          add_menu_open.set(false);
          if (on_exec_add_item) on_exec_add_item(add_menu_items[static_cast<size_t>(idx)]);
          e.stop();
          return true;
        }
      }
      if (extra_keydown && extra_keydown(e)) return true;
      if (e.vk == el::Key::kEnter) {
        // Alt+Enter 与 Ctrl+Shift+Enter 不换行也不提交，纯 Shift+Enter 保留原生换行
        if (e.alt || (e.shift && e.ctrl)) {
          e.stop();
          return true;
        }
        if (e.shift) return false;
        if (e.repeat) {
          e.stop();
          return true;
        }
        if (on_submit) on_submit(e.ctrl);
        e.stop();
        return true;
      }
      return false;
    };

    const bool has_draft = !draft_val.empty();
    const el::ui::InputEditState es = edit_state.get();
    std::vector<el::ui::ContextMenuItem> composer_ctx_items = {
        {L"undo", std::wstring(ctrl->tr(L"撤销", L"Undo")), {}, L"Ctrl+Z", !es.canUndo || mp.readonly},
        {L"redo", std::wstring(ctrl->tr(L"重做", L"Redo")), {}, L"Ctrl+Y", !es.canRedo || mp.readonly},
        {L"cut", std::wstring(ctrl->tr(L"剪切", L"Cut")), {}, L"Ctrl+X", !es.hasSelection || mp.readonly, true},
        {L"copy", std::wstring(ctrl->tr(L"复制", L"Copy")), {}, L"Ctrl+C", !es.hasSelection},
        {L"paste", std::wstring(ctrl->tr(L"粘贴", L"Paste")), {}, L"Ctrl+V", mp.readonly},
        {L"select_all", std::wstring(ctrl->tr(L"全选", L"Select All")), {}, L"Ctrl+A", !has_draft, true},
    };
    el::ui::ContextMenuProps cm;
    cm.items = &composer_ctx_items;
    cm.minWidth = 176.f;
    cm.onCommand = [edit_cmd_req](const std::wstring& key) mutable {
      el::ui::InputEditCommand cmd = el::ui::InputEditCommand::None;
      if (key == L"undo") cmd = el::ui::InputEditCommand::Undo;
      else if (key == L"redo") cmd = el::ui::InputEditCommand::Redo;
      else if (key == L"cut") cmd = el::ui::InputEditCommand::Cut;
      else if (key == L"copy") cmd = el::ui::InputEditCommand::Copy;
      else if (key == L"paste") cmd = el::ui::InputEditCommand::Paste;
      else if (key == L"select_all") cmd = el::ui::InputEditCommand::SelectAll;
      if (cmd != el::ui::InputEditCommand::None) {
        el::ui::InputCommandRequest next = edit_cmd_req.peek();
        next.seq += 1u;
        next.cmd = cmd;
        edit_cmd_req.set(next);
      }
    };

    el::ui::ContextMenu(
        cm,
        [&]() { el::ui::Mention(mp, el::Mod().fillMaxWidth()); },
        el::Mod().fillMaxWidth());
  });
}

}  // namespace dsh::ui
