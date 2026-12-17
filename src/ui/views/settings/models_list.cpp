#include "ui/views/settings/models_form_sections.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

std::string trimUtf8(std::string s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.erase(s.begin());
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.pop_back();
  }
  return s;
}

std::string toLowerAscii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool hasModality(const compat::ModelDefinition& m, std::string_view kind) {
  if (m.input_modalities.empty()) return kind == "text";
  return std::find(m.input_modalities.begin(), m.input_modalities.end(), kind) != m.input_modalities.end();
}

void setModality(compat::ModelDefinition& m, std::string_view kind, bool enabled) {
  if (m.input_modalities.empty()) m.input_modalities = {"text"};
  auto it = std::find(m.input_modalities.begin(), m.input_modalities.end(), kind);
  if (enabled && it == m.input_modalities.end()) {
    m.input_modalities.emplace_back(kind);
  } else if (!enabled && it != m.input_modalities.end() && m.input_modalities.size() > 1) {
    m.input_modalities.erase(it);
  }
}

// 将模型行从 from 位置移动至 dest 位置，同步维护容量原始文本、稳定行 UID 及展开行索引
void moveModelRow(ProviderEditorDraft& d, size_t from, size_t dest) {
  if (from >= d.models.size() || dest >= d.models.size() || from == dest) return;
  syncDraftCapacityTexts(d);
  if (from < dest) {
    std::rotate(d.models.begin() + static_cast<ptrdiff_t>(from),
                d.models.begin() + static_cast<ptrdiff_t>(from + 1),
                d.models.begin() + static_cast<ptrdiff_t>(dest + 1));
    std::rotate(d.model_capacity_texts.begin() + static_cast<ptrdiff_t>(from),
                d.model_capacity_texts.begin() + static_cast<ptrdiff_t>(from + 1),
                d.model_capacity_texts.begin() + static_cast<ptrdiff_t>(dest + 1));
    std::rotate(d.model_row_uids.begin() + static_cast<ptrdiff_t>(from),
                d.model_row_uids.begin() + static_cast<ptrdiff_t>(from + 1),
                d.model_row_uids.begin() + static_cast<ptrdiff_t>(dest + 1));
    std::rotate(d.model_effort_uids.begin() + static_cast<ptrdiff_t>(from),
                d.model_effort_uids.begin() + static_cast<ptrdiff_t>(from + 1),
                d.model_effort_uids.begin() + static_cast<ptrdiff_t>(dest + 1));
    if (d.expanded_model_idx == static_cast<int>(from)) {
      d.expanded_model_idx = static_cast<int>(dest);
    } else if (d.expanded_model_idx > static_cast<int>(from) &&
               d.expanded_model_idx <= static_cast<int>(dest)) {
      --d.expanded_model_idx;
    }
  } else {
    std::rotate(d.models.begin() + static_cast<ptrdiff_t>(dest),
                d.models.begin() + static_cast<ptrdiff_t>(from),
                d.models.begin() + static_cast<ptrdiff_t>(from + 1));
    std::rotate(d.model_capacity_texts.begin() + static_cast<ptrdiff_t>(dest),
                d.model_capacity_texts.begin() + static_cast<ptrdiff_t>(from),
                d.model_capacity_texts.begin() + static_cast<ptrdiff_t>(from + 1));
    std::rotate(d.model_row_uids.begin() + static_cast<ptrdiff_t>(dest),
                d.model_row_uids.begin() + static_cast<ptrdiff_t>(from),
                d.model_row_uids.begin() + static_cast<ptrdiff_t>(from + 1));
    std::rotate(d.model_effort_uids.begin() + static_cast<ptrdiff_t>(dest),
                d.model_effort_uids.begin() + static_cast<ptrdiff_t>(from),
                d.model_effort_uids.begin() + static_cast<ptrdiff_t>(from + 1));
    if (d.expanded_model_idx == static_cast<int>(from)) {
      d.expanded_model_idx = static_cast<int>(dest);
    } else if (d.expanded_model_idx >= static_cast<int>(dest) &&
               d.expanded_model_idx < static_cast<int>(from)) {
      ++d.expanded_model_idx;
    }
  }
  d.models_overridden = true;
}

// 模型行容器视觉：绘制细边框 + 拖拽排序落点蓝线与左侧指示箭头（对齐原版 data-drop-target）
struct ModelEntryVisual : el::VisualBase {
  el::Color border_col{0u};
  el::Color accent_col{0u};
  float radius = 14.f;
  int drop_indicator = 0;  // -1: 上边缘落点线, 0: 无, +1: 下边缘落点线
};

void drawModelEntryBorder(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ModelEntryVisual*>(vp);
  if (v.border_col.a() > 0 && v.bounds.w > 2.f && v.bounds.h > 2.f) {
    cv.strokeRoundRect(v.bounds, v.radius, v.border_col, 1.f);
  }
}

void drawModelEntryDropIndicator(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ModelEntryVisual*>(vp);
  if (v.drop_indicator == 0 || v.bounds.w <= 8.f) return;
  const float y = (v.drop_indicator < 0) ? (v.bounds.y - 4.f) : (v.bounds.y + v.bounds.h + 4.f);
  cv.fillRect({v.bounds.x + 4.f, y - 1.f, v.bounds.w - 4.f, 2.f}, v.accent_col);
  cv.drawLine({v.bounds.x, y - 4.f}, {v.bounds.x + 4.5f, y}, v.accent_col, 1.8f);
  cv.drawLine({v.bounds.x, y + 4.f}, {v.bounds.x + 4.5f, y}, v.accent_col, 1.8f);
}

// 根据鼠标窗口纵坐标与各行实时布局矩形，计算最近的拖拽落点（对齐 ModelRow.tsx rowHalf）
bool resolveDragDropTarget(const std::vector<el::NodeRef>& refs,
                           float pointer_win_y,
                           int source_idx,
                           int& out_target,
                           bool& out_after) {
  int best_idx = -1;
  float best_dist = std::numeric_limits<float>::max();
  bool best_after = false;

  for (size_t j = 0; j < refs.size(); ++j) {
    el::Rect r{};
    if (!el::nodeWindowRect(refs[j], &r) || r.h <= 0.f) continue;
    if (pointer_win_y >= r.y && pointer_win_y <= r.y + r.h) {
      best_idx = static_cast<int>(j);
      best_after = (pointer_win_y >= r.y + r.h * 0.5f);
      best_dist = 0.f;
      break;
    }
    const float cy = r.y + r.h * 0.5f;
    const float dist = std::abs(pointer_win_y - cy);
    if (dist < best_dist) {
      best_dist = dist;
      best_idx = static_cast<int>(j);
      best_after = (pointer_win_y >= cy);
    }
  }
  if (best_idx < 0 || best_idx == source_idx) {
    out_target = -1;
    out_after = false;
    return false;
  }
  // 若落点恰好等价于原位（例如拖到上一行下半部或下一行上半部），取消指示线避免误导
  int dest = best_idx + (best_after ? 1 : 0);
  if (source_idx < dest) --dest;
  if (dest == source_idx) {
    out_target = -1;
    out_after = false;
    return false;
  }
  out_target = best_idx;
  out_after = best_after;
  return true;
}

}  // namespace

void renderModelCatalogEditor(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<ProviderEditorDraft> draft_st,
                              bool is_deepseek,
                              bool is_custom_declared,
                              bool is_create_custom,
                              const ProtocolReasoningRule& reasoning_rule,
                              bool probe_blocked,
                              const std::wstring& probe_blocked_tip) {
  const ProviderEditorDraft snap = draft_st.get();
  const std::string catalog_id =
      (!is_deepseek && !is_custom_declared)
          ? (snap.target_id == "__add__" ? snap.catalog_choice_id : snap.target_id)
          : std::string{};
  const bool askable = !catalog_id.empty() || !trimUtf8(utf::wideToUtf8(snap.base_url)).empty();

  // 记录本帧所有模型行的 NodeRef，供抓手捕获指针期间查询窗口几何实现精准拖拽排序
  auto row_refs = el::ui::UseState(std::make_shared<std::vector<el::NodeRef>>()).peek();
  row_refs->assign(snap.models.size(), el::NodeRef{});

  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 12.f, 0.f, 0.f).gapSize(12.f), [&]() {
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));

    // 顶栏：左侧「模型目录」+ 继承/自定义态副标；右侧「恢复默认模型」与「获取可用模型」轻量链接按钮
    el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Start).gapSize(8.f), [&]() {
      el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
        renderModelsFieldLabel(ctrl->tr(L"模型目录", L"Models"), pal);
        if (!is_create_custom) {
          el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
          mf.size = 12.f;
          el::ui::TextProps mp{
              snap.models_overridden
                  ? ctrl->tr(L"已自定义模型目录", L"Customized model catalog")
                  : ctrl->tr(L"正在使用适配器默认模型", L"Using the adapter defaults"),
              el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          mp.fontSpec = &mf;
          el::ui::Text(mp);
        }
      });

      if (!is_custom_declared && snap.models_overridden) {
        el::ui::Key(0x6D6F644C01ULL, [&]() {
          renderLinkTextBtn(
              pal, ctrl->tr(L"恢复默认模型", L"Restore defaults"), false, {},
              [draft_st, is_deepseek, catalog_id]() mutable {
                auto d = draft_st.peek();
                if (is_deepseek) {
                  d.models = defaultDeepSeekCatalog();
                } else if (const auto* spec = findCatalogProviderSpec(catalog_id)) {
                  d.models = spec->profile.models;
                }
                d.models_overridden = false;
                d.expanded_model_idx = -1;
                d.model_capacity_texts.clear();
                d.model_row_uids.clear();
                d.model_effort_uids.clear();
                syncDraftCapacityTexts(d);
                draft_st.set(std::move(d));
              });
        });
      }

      if (!is_deepseek) {
        el::ui::Key(0x6D6F644C02ULL, [&]() {
        const bool fetch_disabled = snap.fetching_models || !askable || probe_blocked;
        std::wstring fetch_tip;
        if (probe_blocked) fetch_tip = probe_blocked_tip;
        else if (!askable) {
          fetch_tip = std::wstring(ctrl->tr(L"请先填写 API 地址，再获取。", L"Enter the base URL first, then fetch."));
        }

        renderLinkTextBtn(
            pal,
            snap.fetching_models ? ctrl->tr(L"正在询问提供商…", L"Asking the provider…")
                                 : ctrl->tr(L"获取可用模型", L"Fetch available models"),
            fetch_disabled, fetch_tip,
            [ctrl, draft_st, catalog_id]() mutable {
              auto d = draft_st.peek();
              d.error_msg.clear();

              const std::string base_u = trimUtf8(utf::wideToUtf8(d.base_url));
              const std::string typed_k = trimUtf8(utf::wideToUtf8(d.key_input));
              const bool use_raw = !typed_k.empty();
              const std::string key_arg = use_raw ? typed_k : d.key_ref;
              const bool has_key_for_probe =
                  use_raw || (!d.key_ref.empty() && ctrl->describeCredentialRef(d.key_ref).configured);

              // 当配置了 API 地址且具备凭据（或非目录提供商）时优先实时探测远端接口；失败或无凭据时回退内置目录
              if (!base_u.empty() && (catalog_id.empty() || has_key_for_probe)) {
                static std::atomic<uint64_t> g_fetch_req_seq{1};
                const uint64_t req_gen = g_fetch_req_seq.fetch_add(1, std::memory_order_relaxed);
                const std::string expected_target = d.target_id;
                const std::string expected_catalog = d.catalog_choice_id;
                d.fetch_req_gen = req_gen;
                d.fetching_models = true;
                const std::string proto_u = utf::wideToUtf8(d.protocol);
                draft_st.set(std::move(d));

                ctrl->discoverProviderModelsAsync(
                    base_u, proto_u, key_arg, use_raw,
                    [ctrl, draft_st, catalog_id, req_gen, expected_target,
                     expected_catalog](Result<std::vector<compat::ModelDefinition>> res) mutable {
                      if (!draft_st.valid()) return;
                      auto cur = draft_st.peek();
                      // 仅当回包仍对应当前草稿的同一次探测请求时才回写，防止切换/取消提供商后错写串台
                      if (!cur.fetching_models || cur.fetch_req_gen != req_gen ||
                          cur.target_id != expected_target || cur.catalog_choice_id != expected_catalog) {
                        return;
                      }
                      cur.fetching_models = false;
                      if (res && !res.value().empty()) {
                        cur.candidates = std::move(res.value());
                      } else if (!catalog_id.empty()) {
                        if (const auto* spec = findCatalogProviderSpec(catalog_id);
                            spec != nullptr && !spec->profile.models.empty()) {
                          cur.candidates = spec->profile.models;
                        } else {
                          cur.error_msg = res ? std::wstring(ctrl->tr(L"该提供商没有列出任何模型，请手动添加。",
                                                                      L"The provider listed no models. Add them by hand."))
                                              : utf::utf8ToWide(res.error().message);
                          draft_st.set(std::move(cur));
                          return;
                        }
                      } else {
                        cur.error_msg = res ? std::wstring(ctrl->tr(L"该提供商没有列出任何模型，请手动添加。",
                                                                    L"The provider listed no models. Add them by hand."))
                                            : utf::utf8ToWide(res.error().message);
                        draft_st.set(std::move(cur));
                        return;
                      }
                      cur.picked_ids.clear();
                      for (const auto& existing : cur.models) {
                        if (!existing.id.empty()) cur.picked_ids.insert(existing.id);
                      }
                      if (cur.picked_ids.empty()) {
                        for (const auto& c : cur.candidates) cur.picked_ids.insert(c.id);
                      }
                      cur.fetch_search.clear();
                      cur.fetch_modal_open = true;
                      draft_st.set(std::move(cur));
                    });
                return;
              }

              if (!catalog_id.empty()) {
                if (const auto* spec = findCatalogProviderSpec(catalog_id);
                    spec != nullptr && !spec->profile.models.empty()) {
                  d.candidates = spec->profile.models;
                  d.picked_ids.clear();
                  for (const auto& ex : d.models) {
                    if (!ex.id.empty()) d.picked_ids.insert(ex.id);
                  }
                  if (d.picked_ids.empty()) {
                    for (const auto& c : d.candidates) d.picked_ids.insert(c.id);
                  }
                  d.fetch_search.clear();
                  d.fetch_modal_open = true;
                  draft_st.set(std::move(d));
                  return;
                }
              }
            });
        });
      }
    });

    // 空列表虚线占位框（对齐原版 .modelEmpty）
    if (snap.models.empty()) {
      renderDashedSlotBox(pal, 16.f, 0.f, {}, [&]() {
        el::ui::Box(
            el::Mod().fillMaxWidth().padding(14.f, 12.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
            [&]() {
              el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
              ef.size = 12.f;
              el::ui::TextProps ep{
                  ctrl->tr(L"模型选择器中将不显示任何模型；目录外 ID 仍可直接发送。",
                           L"No models will be shown in the selector. Unlisted IDs can still be sent directly."),
                  el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              ep.fontSpec = &ef;
              el::ui::Text(ep);
            });
      });
    }

    // 逐行渲染 ModelRow（对齐原版 .modelEntry：轻细边框 + 14px 圆角 + 5 列网格 + 拖拽落点蓝线）
    for (size_t idx = 0; idx < snap.models.size(); ++idx) {
      const auto& m = snap.models[idx];
      const bool row_open = (snap.expanded_model_idx == static_cast<int>(idx));
      const bool is_dragging_me = (snap.drag_active && snap.drag_source_idx == static_cast<int>(idx));
      int drop_ind = 0;
      if (snap.drag_active && snap.drag_target_idx == static_cast<int>(idx)) {
        drop_ind = snap.drag_drop_after ? 1 : -1;
      }
      const std::wstring cw_text =
          idx < snap.model_capacity_texts.size() ? snap.model_capacity_texts[idx].first : formatCapacityShort(m.context_window);
      const std::wstring mt_text =
          idx < snap.model_capacity_texts.size() ? snap.model_capacity_texts[idx].second : formatCapacityShort(m.max_tokens);

      const uint64_t row_key =
          (idx < snap.model_row_uids.size() && snap.model_row_uids[idx] != 0u)
              ? (0x90DE0000ULL ^ snap.model_row_uids[idx])
              : (0x90DE0000ULL + idx);
      el::ui::Key(row_key, [&]() {
        auto entry_vis = std::make_shared<ModelEntryVisual>();
        entry_vis->border_col = pal.border_hairline;
        entry_vis->accent_col = pal.accent;
        entry_vis->radius = 14.f;
        entry_vis->drop_indicator = drop_ind;

        el::EmitSpec entry_spec;
        entry_spec.kind = el::ComponentKind::Box;
        entry_spec.layout = el::LayoutKind::Column;
        entry_spec.visual = std::move(entry_vis);
        entry_spec.draw = &drawModelEntryBorder;
        entry_spec.drawOver = &drawModelEntryDropIndicator;
        entry_spec.hitTestable = true;

        const el::NodeRef row_node = el::Emit(
            entry_spec,
            el::Mod()
                .fillMaxWidth()
                .padding(8.f, 8.f)
                .opacity(is_dragging_me ? 0.5f : 1.f)
                .gapSize(6.f),
            [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                // 1) 28px 拖拽抓手（指针捕获实时追踪目标行并绘制落点蓝线，支持方向键上下重排）
                el::ui::TooltipProps gtip;
                gtip.text = ctrl->tr(L"拖动排序，或聚焦后按上下方向键调整顺序",
                                     L"Drag to reorder, or press Up/Down arrows while focused.");
                gtip.placement = el::Placement::AboveStart;
                gtip.showAfter = 300;
                gtip.showArrow = false;
                el::ui::Tooltip(gtip, [&]() {
                  el::EmitSpec grip_spec;
                  grip_spec.kind = el::ComponentKind::Box;
                  grip_spec.layout = el::LayoutKind::Row;
                  grip_spec.focusable = true;
                  grip_spec.hitTestable = true;
                  grip_spec.onEvent = [draft_st, row_refs, idx](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      auto d = draft_st.peek();
                      d.drag_source_idx = static_cast<int>(idx);
                      d.drag_target_idx = -1;
                      d.drag_drop_after = false;
                      d.drag_active = false;
                      d.drag_start_y = ev.windowPos.y;
                      draft_st.set(std::move(d));
                      ev.stop();
                      return true;
                    }
                    if (ev.type == el::EventType::PointerMove) {
                      auto d = draft_st.peek();
                      if (d.drag_source_idx != static_cast<int>(idx)) return false;
                      const bool next_active =
                          d.drag_active || (std::abs(ev.windowPos.y - d.drag_start_y) >= 4.f);
                      int next_target = -1;
                      bool next_after = false;
                      if (next_active) {
                        resolveDragDropTarget(*row_refs, ev.windowPos.y, static_cast<int>(idx),
                                              next_target, next_after);
                      }
                      if (next_active != d.drag_active ||
                          next_target != d.drag_target_idx ||
                          next_after != d.drag_drop_after) {
                        d.drag_active = next_active;
                        d.drag_target_idx = next_target;
                        d.drag_drop_after = next_after;
                        draft_st.set(std::move(d));
                      }
                      ev.stop();
                      return true;
                    }
                    if (ev.type == el::EventType::PointerUp && ev.button == 0) {
                      auto d = draft_st.peek();
                      if (d.drag_source_idx != static_cast<int>(idx)) return false;
                      const bool cancelled = (ev.windowPos.x < -1e5f || ev.windowPos.y < -1e5f);
                      if (!cancelled && d.drag_active && d.drag_target_idx >= 0) {
                        int dest = d.drag_target_idx + (d.drag_drop_after ? 1 : 0);
                        if (static_cast<int>(idx) < dest) --dest;
                        if (dest >= 0 && dest < static_cast<int>(d.models.size())) {
                          moveModelRow(d, idx, static_cast<size_t>(dest));
                        }
                      }
                      d.drag_source_idx = -1;
                      d.drag_target_idx = -1;
                      d.drag_drop_after = false;
                      d.drag_active = false;
                      draft_st.set(std::move(d));
                      ev.stop();
                      return true;
                    }
                    if (ev.type == el::EventType::KeyDown) {
                      if (ev.vk == el::Key::kUp && idx > 0) {
                        auto d = draft_st.peek();
                        moveModelRow(d, idx, idx - 1);
                        draft_st.set(std::move(d));
                        ev.stop();
                        return true;
                      }
                      if (ev.vk == el::Key::kDown) {
                        auto d = draft_st.peek();
                        if (idx + 1 < d.models.size()) {
                          moveModelRow(d, idx, idx + 1);
                          draft_st.set(std::move(d));
                        }
                        ev.stop();
                        return true;
                      }
                    }
                    return false;
                  };
                  el::Emit(
                      grip_spec,
                      el::Mod()
                          .fixedWidth(28.f)
                          .fixedHeight(28.f)
                          .radius(8.f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center)
                          .cursorShape(el::CursorShape::Hand),
                      [&]() { renderDshIcon(DshIcon::DragHandle, 14.f, pal.text_tertiary); });
                });

                // 2-3) 折叠态展示原版简洁摘要文本（点击即展开编辑），展开或新建空行时展示双输入框（独立 Key 隔离 Hook 槽位）
                const bool show_inputs = row_open || m.id.empty();
                el::ui::Key(0x6D6F647200ULL ^ (show_inputs ? 1ULL : 0ULL), [&]() {
                if (!show_inputs) {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .growWeight(2.4f)
                          .fixedHeight(32.f)
                          .padding(8.f, 0.f)
                          .gapSize(10.f)
                          .alignItems(el::Align::Center)
                          .clipContent()
                          .cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                      el::ui::makeActivatableHandler([draft_st, idx]() mutable {
                        auto d = draft_st.peek();
                        d.expanded_model_idx = static_cast<int>(idx);
                        draft_st.set(std::move(d));
                      }),
                      [&]() {
                        const std::wstring id_w = utf::utf8ToWide(m.id);
                        el::FontSpec idf = el::Tok::font(el::Tk::kFontBase);
                        idf.size = 14.f;
                        idf.weight = 400;
                        el::ui::TextProps idp{id_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        idp.fontSpec = &idf;
                        idp.maxLines = 1;
                        idp.ellipsis = true;
                        el::ui::Text(idp, el::Mod().maxSize(220.f, 32.f));

                        if (!m.name.empty() && m.name != m.id) {
                          const std::wstring name_w = utf::utf8ToWide(m.name);
                          el::FontSpec nmf = el::Tok::font(el::Tk::kFontBase);
                          nmf.size = 13.f;
                          el::ui::TextProps nmp{name_w, el::Tk::kFontBase,
                                                el::Tk::kColorTextPlaceholder};
                          nmp.fontSpec = &nmf;
                          nmp.maxLines = 1;
                          nmp.ellipsis = true;
                          el::ui::Text(nmp, el::Mod().growWeight(1.f));
                        }
                      },
                      pal.bg_active, true);
                } else {
                  // 2) 1.4fr 模型 ID（32px 高度、9px 圆角）
                  el::ui::InputProps id_in;
                  id_in.value = utf::utf8ToWide(m.id);
                  id_in.placeholder = ctrl->tr(L"模型 ID", L"Model ID");
                  id_in.size = el::ControlSize::Md;
                  id_in.onChange = [draft_st, idx](std::wstring v) mutable {
                    auto d = draft_st.peek();
                    if (idx < d.models.size()) {
                      d.models[idx].id = utf::wideToUtf8(v);
                      d.expanded_model_idx = static_cast<int>(idx);
                      d.models_overridden = true;
                      draft_st.set(std::move(d));
                    }
                  };
                  id_in.onBlur = [draft_st, idx]() mutable {
                    auto d = draft_st.peek();
                    if (idx < d.models.size()) {
                      const std::string tr_id = trimUtf8(d.models[idx].id);
                      if (tr_id != d.models[idx].id) {
                        d.models[idx].id = tr_id;
                        draft_st.set(std::move(d));
                      }
                    }
                  };
                  el::ui::Input(id_in, el::Mod().growWeight(1.4f));

                  // 3) 1.0fr 显示名称
                  el::ui::InputProps nm_in;
                  nm_in.value = utf::utf8ToWide(m.name == m.id ? std::string{} : m.name);
                  nm_in.placeholder = ctrl->tr(L"显示名称", L"Display name");
                  nm_in.size = el::ControlSize::Md;
                  nm_in.onChange = [draft_st, idx](std::wstring v) mutable {
                    auto d = draft_st.peek();
                    if (idx < d.models.size()) {
                      d.models[idx].name = v.empty() ? std::string{} : utf::wideToUtf8(v);
                      d.models_overridden = true;
                      draft_st.set(std::move(d));
                    }
                  };
                  el::ui::Input(nm_in, el::Mod().growWeight(1.f));
                }
                });

                // 4) 28px 展开模型选项（透明底，仅悬停显底色，对齐原版 .iconButton）
                renderDshTooltip(
                    row_open ? ctrl->tr(L"收起模型选项", L"Hide model options")
                             : ctrl->tr(L"展开模型选项", L"Model options"),
                    el::Placement::AboveCenter,
                    [&]() {
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod()
                              .fixedWidth(28.f)
                              .fixedHeight(28.f)
                              .alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center)
                              .cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                          el::ui::makeActivatableHandler([draft_st, idx, row_open]() mutable {
                            auto d = draft_st.peek();
                            d.expanded_model_idx = row_open ? -1 : static_cast<int>(idx);
                            draft_st.set(std::move(d));
                          }),
                          [&]() {
                            renderDshIcon(row_open ? DshIcon::ChevronDown : DshIcon::ChevronRight,
                                          14.f, pal.text_tertiary);
                          },
                          pal.bg_active, true);
                    },
                    {}, 350);

                // 5) 28px 删除该模型行（透明底，悬停泛红，对齐原版 .iconButtonDanger）
                renderDshTooltip(
                    ctrl->tr(L"移除模型", L"Remove model"),
                    el::Placement::AboveCenter,
                    [&]() {
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod()
                              .fixedWidth(28.f)
                              .fixedHeight(28.f)
                              .alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center)
                              .cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.hover_danger, 8.f, el::Color(0u), 0.f,
                          el::ui::makeActivatableHandler([draft_st, idx]() mutable {
                            auto d = draft_st.peek();
                            if (idx < d.models.size()) {
                              syncDraftCapacityTexts(d);
                              d.models.erase(d.models.begin() + static_cast<ptrdiff_t>(idx));
                              d.model_capacity_texts.erase(d.model_capacity_texts.begin() + static_cast<ptrdiff_t>(idx));
                              if (idx < d.model_row_uids.size()) {
                                d.model_row_uids.erase(d.model_row_uids.begin() + static_cast<ptrdiff_t>(idx));
                              }
                              if (idx < d.model_effort_uids.size()) {
                                d.model_effort_uids.erase(d.model_effort_uids.begin() + static_cast<ptrdiff_t>(idx));
                              }
                              if (d.expanded_model_idx == static_cast<int>(idx)) d.expanded_model_idx = -1;
                              else if (d.expanded_model_idx > static_cast<int>(idx)) --d.expanded_model_idx;
                              d.models_overridden = true;
                              draft_st.set(std::move(d));
                            }
                          }),
                          [&]() { renderDshIcon(DshIcon::Trash, 14.f, pal.danger); },
                          pal.danger.withAlpha(0.18f), true);
                    },
                    {}, 350);
              });

              // 展开的模型详情（独立 Key 隔离内部 Input/Select 槽位）
              el::ui::Key(0x6D6F646400ULL, [&]() {
              if (row_open) {
                el::ui::Column(el::Mod().fillMaxWidth().padding(34.f, 14.f, 62.f, 6.f).gapSize(16.f), [&]() {
                  bool cw_bad = false;
                  (void)parseCapacityStrict(cw_text, cw_bad);
                  bool mt_bad = false;
                  (void)parseCapacityStrict(mt_text, mt_bad);

                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::End), [&]() {
                    el::ui::Column(el::Mod().growWeight(1.4f).gapSize(6.f), [&]() {
                      renderModelsFieldLabel(ctrl->tr(L"上下文窗口", L"Context window"), pal, {}, true);
                      el::ui::InputProps cw_in;
                      cw_in.value = cw_text;
                      cw_in.placeholder = L"1M";
                      cw_in.size = el::ControlSize::Md;
                      cw_in.invalid = cw_bad;
                      cw_in.onChange = [draft_st, idx](std::wstring v) mutable {
                        auto d = draft_st.peek();
                        if (idx < d.models.size()) {
                          syncDraftCapacityTexts(d);
                          d.model_capacity_texts[idx].first = v;
                          bool bad = false;
                          auto parsed = parseCapacityStrict(v, bad);
                          if (!bad) d.models[idx].context_window = parsed.value_or(0);
                          d.models_overridden = true;
                          draft_st.set(std::move(d));
                        }
                      };
                      el::ui::Input(cw_in, el::Mod().fillMaxWidth());
                    });

                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                      renderModelsFieldLabel(ctrl->tr(L"最大输出 token 数", L"Max output tokens"), pal, {}, true);
                      el::ui::InputProps mt_in;
                      mt_in.value = mt_text;
                      mt_in.placeholder = is_deepseek ? L"256K" : L"128K";
                      mt_in.size = el::ControlSize::Md;
                      mt_in.invalid = mt_bad;
                      mt_in.onChange = [draft_st, idx](std::wstring v) mutable {
                        auto d = draft_st.peek();
                        if (idx < d.models.size()) {
                          syncDraftCapacityTexts(d);
                          d.model_capacity_texts[idx].second = v;
                          bool bad = false;
                          auto parsed = parseCapacityStrict(v, bad);
                          if (!bad) d.models[idx].max_tokens = static_cast<int>(parsed.value_or(0));
                          d.models_overridden = true;
                          draft_st.set(std::move(d));
                        }
                      };
                      el::ui::Input(mt_in, el::Mod().fillMaxWidth());
                    });
                  });

                  // 输入类型（方角黑白复选框，文本 / 图片；至少保留 1 项，防止全部取消）
                  const bool has_txt = hasModality(m, "text");
                  const bool has_img = hasModality(m, "image");
                  const int mod_cnt = (has_txt ? 1 : 0) + (has_img ? 1 : 0);
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                    renderModelsFieldLabel(ctrl->tr(L"输入类型", L"Input types"), pal, {}, true);
                    el::ui::Row(el::Mod().gapSize(18.f).alignItems(el::Align::Center), [&]() {
                      renderMonochromeCheckbox(
                          pal, ctrl->tr(L"文本", L"Text"), has_txt, (mod_cnt <= 1 && has_txt),
                          [draft_st, idx](bool v) mutable {
                            auto d = draft_st.peek();
                            if (idx < d.models.size()) {
                              setModality(d.models[idx], "text", v);
                              d.models_overridden = true;
                              draft_st.set(std::move(d));
                            }
                          });

                      renderMonochromeCheckbox(
                          pal, ctrl->tr(L"图片", L"Image"), has_img, (mod_cnt <= 1 && has_img),
                          [draft_st, idx](bool v) mutable {
                            auto d = draft_st.peek();
                            if (idx < d.models.size()) {
                              setModality(d.models[idx], "image", v);
                              d.models_overridden = true;
                              draft_st.set(std::move(d));
                            }
                          });
                    });
                  });

                  // 推理等级（对齐原版 ModelReasoningEfforts.tsx：黑白开关 + 动态键值对表 + Gemini 四档约束）
                  if (!is_deepseek) {
                    renderModelReasoningEfforts(ctrl, pal, draft_st, idx, reasoning_rule);
                  }
                });
              }
              });
            });
        if (idx < row_refs->size()) (*row_refs)[idx] = row_node;
      });
    }

    // 底部「+ 添加模型」按钮（对齐原版 .addModelButton：高 32px、10px 圆角、轻描边、自适应内容宽度）
    el::ui::Row(el::Mod().fillMaxWidth(), [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod()
              .fixedHeight(32.f)
              .padding(10.f, 0.f)
              .gapSize(6.f)
              .alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 10.f, pal.border_card, 1.f,
          el::ui::makeActivatableHandler([draft_st, is_deepseek]() mutable {
            auto d = draft_st.peek();
            syncDraftCapacityTexts(d);
            compat::ModelDefinition nm;
            // DeepSeek 新增模型行默认开启文本与图片输入，其余提供商默认纯文本
            nm.input_modalities =
                is_deepseek ? std::vector<std::string>{"text", "image"} : std::vector<std::string>{"text"};
            d.models.push_back(std::move(nm));
            d.model_capacity_texts.emplace_back(L"", L"");
            d.model_row_uids.push_back(d.next_model_row_uid++);
            d.model_effort_uids.emplace_back();
            // 新增行立即置为展开编辑态，避免键入首字符后因 m.id 非空瞬间折叠失焦
            d.expanded_model_idx = static_cast<int>(d.models.size() - 1);
            d.models_overridden = true;
            draft_st.set(std::move(d));
          }),
          [&]() {
            renderVecIcon(L"plus", 13.f, pal.text_primary);
            el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
            af.size = 12.f;
            el::ui::TextProps ap{ctrl->tr(L"添加模型", L"Add model"),
                                 el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            ap.fontSpec = &af;
            el::ui::Text(ap);
          },
          pal.bg_active, true);
    });
  });

  // 在线/目录模型选择弹窗（独立 Key 隔离 6+ Dialog Hook）
  el::ui::Key(0x6665746368ULL, [&]() {
  el::ui::DialogProps fp;
  fp.title = ctrl->tr(L"选择模型", L"Choose models");
  fp.width = 520.f;
  fp.onClose = [draft_st]() mutable {
    auto d = draft_st.peek();
    d.fetch_modal_open = false;
    draft_st.set(std::move(d));
  };
  el::ui::Dialog(
      fp,
      [&]() {
        const auto cur = draft_st.get();
        const std::string q_low = toLowerAscii(trimUtf8(utf::wideToUtf8(cur.fetch_search)));

        std::vector<size_t> vis_indices;
        for (size_t i = 0; i < cur.candidates.size(); ++i) {
          if (q_low.empty()) {
            vis_indices.push_back(i);
          } else {
            const std::string id_l = toLowerAscii(cur.candidates[i].id);
            const std::string nm_l = toLowerAscii(cur.candidates[i].name);
            if (id_l.find(q_low) != std::string::npos || nm_l.find(q_low) != std::string::npos) {
              vis_indices.push_back(i);
            }
          }
        }
        bool all_vis_picked = !vis_indices.empty();
        for (size_t vi : vis_indices) {
          if (!cur.picked_ids.contains(cur.candidates[vi].id)) {
            all_vis_picked = false;
            break;
          }
        }

        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
          df.size = 12.5f;
          el::ui::TextProps dp{
              ctrl->tr(L"以下是模型提供商的可用模型，勾选的模型即为模型列表。",
                       L"These are the models this provider has available. Checked models make up the list."),
              el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          dp.fontSpec = &df;
          el::ui::Text(dp, el::Mod().fillMaxWidth());

          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            el::ui::InputProps sin;
            sin.value = cur.fetch_search;
            sin.placeholder = ctrl->tr(L"搜索模型", L"Search models");
            sin.clearable = true;
            sin.size = el::ControlSize::Md;
            sin.onChange = [draft_st](std::wstring v) mutable {
              auto d = draft_st.peek();
              d.fetch_search = std::move(v);
              draft_st.set(std::move(d));
            };
            el::ui::Input(sin, el::Mod().growWeight(1.f));

            renderLinkTextBtn(
                pal,
                all_vis_picked ? ctrl->tr(L"取消全选", L"Deselect all")
                               : ctrl->tr(L"全选", L"Select all"),
                vis_indices.empty(), {},
                [draft_st, vis_indices, all_vis_picked]() mutable {
                  auto d = draft_st.peek();
                  for (size_t vi : vis_indices) {
                    if (vi >= d.candidates.size()) continue;
                    if (all_vis_picked) d.picked_ids.erase(d.candidates[vi].id);
                    else d.picked_ids.insert(d.candidates[vi].id);
                  }
                  draft_st.set(std::move(d));
                });
          });

          if (vis_indices.empty()) {
            el::ui::Box(
                el::Mod().fillMaxWidth().padding(0.f, 28.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                [&]() {
                  el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                  ef.size = 13.f;
                  el::ui::TextProps ep{ctrl->tr(L"没有匹配的模型。", L"No matching models."),
                                       el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  ep.fontSpec = &ef;
                  el::ui::Text(ep);
                });
          } else {
            el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().fixedHeight(300.f), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                for (size_t vi : vis_indices) {
                  const auto& cand = cur.candidates[vi];
                  const bool checked = cur.picked_ids.contains(cand.id);
                  std::wstring cand_w = utf::utf8ToWide(cand.id);
                  if (!cand.name.empty() && cand.name != cand.id) {
                    cand_w += L" (" + utf::utf8ToWide(cand.name) + L")";
                  }
                  el::ui::Row(el::Mod().fillMaxWidth().padding(6.f, 5.f).radius(8.f), [&]() {
                    renderMonochromeCheckbox(
                        pal, cand_w, checked, false,
                        [draft_st, cid = cand.id](bool v) mutable {
                          auto d = draft_st.peek();
                          if (v) d.picked_ids.insert(cid);
                          else d.picked_ids.erase(cid);
                          draft_st.set(std::move(d));
                        });
                  });
                }
              });
            });
          }
        });
      },
      snap.fetch_modal_open,
      [&]() {
        // 检查是否会清空已有非空模型列表（对齐原版 fetchKeepOne 守卫）
        std::unordered_set<std::string> cand_set;
        for (const auto& c : snap.candidates) cand_set.insert(c.id);
        size_t kept_count = 0;
        for (const auto& ex : snap.models) {
          if (!cand_set.contains(ex.id) || snap.picked_ids.contains(ex.id)) ++kept_count;
        }
        size_t added_count = 0;
        for (const auto& c : snap.candidates) {
          if (snap.picked_ids.contains(c.id)) ++added_count;
        }
        const bool empties_list = !snap.models.empty() && kept_count == 0 && added_count == 0;

        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          renderSecondaryOutlineBtn(pal, ctrl->tr(L"取消", L"Cancel"), false, false, [draft_st]() mutable {
            auto d = draft_st.peek();
            d.fetch_modal_open = false;
            draft_st.set(std::move(d));
          });

          renderDshTooltip(
              ctrl->tr(L"请至少保留一个勾选的模型。", L"Keep at least one model selected."),
              el::Placement::AboveCenter,
              [&]() {
                renderPrimaryActionBtn(pal, ctrl->tr(L"更新列表", L"Update list"),
                                       empties_list,
                                       [draft_st]() mutable {
                                         auto d = draft_st.peek();
                                         std::unordered_set<std::string> candidate_set;
                                         for (const auto& c : d.candidates) candidate_set.insert(c.id);

                                         std::vector<compat::ModelDefinition> next_models;
                                         std::unordered_set<std::string> kept_ids;
                                         for (const auto& existing : d.models) {
                                           if (!candidate_set.contains(existing.id) || d.picked_ids.contains(existing.id)) {
                                             kept_ids.insert(existing.id);
                                             next_models.push_back(existing);
                                           }
                                         }
                                         for (const auto& c : d.candidates) {
                                           if (d.picked_ids.contains(c.id) && !kept_ids.contains(c.id)) {
                                             next_models.push_back(c);
                                           }
                                         }
                                         d.models = std::move(next_models);
                                         d.expanded_model_idx = -1;
                                         d.models_overridden = true;
                                         d.model_capacity_texts.clear();
                                         d.model_row_uids.clear();
                                         d.model_effort_uids.clear();
                                         syncDraftCapacityTexts(d);
                                         d.fetch_modal_open = false;
                                         draft_st.set(std::move(d));
                                       });
              },
              {}, 250, !empties_list);
        });
      });
  });
}

}  // namespace dsh::ui
