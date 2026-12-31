#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"
#include "ui/widgets/form_controls.h"

#include <cctype>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

// ---- 1. 子智能体专属配置卡片 (SubagentCard) ----
struct SubagentCardDraft {
  std::string sig;
  std::wstring depth_text, active_text;
  std::string default_model;
  bool allow_model_selection = false;
  // 手动勾选的授权模型；默认模型单独记录，渲染时始终强勾且锁定
  std::set<std::string> selected_models;
  // 允许使用父 Agent 当前模型（映射 allow_parent_model）
  bool allow_parent_model = false;
  std::vector<std::string> initial_saved_models;
  std::unordered_set<std::string> reset_keys;
  // 折叠的提供方分组；默认为空=全部展开
  std::unordered_set<std::string> collapsed_groups;
};

// 提供方显示名重名或为空时附带 provider ID，避免默认模型菜单与分组标题歧义
std::wstring subagentProviderLabel(const std::vector<ModelProviderGroupView>& groups,
                                   const ModelProviderGroupView& group) {
  if (group.provider_name.empty()) return utf::utf8ToWide(group.provider_id);
  size_t same = 0;
  for (const auto& other : groups) {
    if (other.provider_name == group.provider_name) ++same;
  }
  if (same > 1) return group.provider_name + L" (" + utf::utf8ToWide(group.provider_id) + L")";
  return group.provider_name;
}

// 默认模型菜单项：显示名重名时附带模型 ID，再带提供方（重名时含 provider ID）
std::wstring subagentModelOptionLabel(const std::vector<ModelProviderGroupView>& groups,
                                      const ModelProviderGroupView& group,
                                      const ModelChoiceItem& model) {
  const std::wstring base = model.display_name.empty() ? utf::utf8ToWide(model.model_id) : model.display_name;
  size_t same = 0;
  for (const auto& g : groups) {
    for (const auto& m : g.models) {
      const std::wstring other = m.display_name.empty() ? utf::utf8ToWide(m.model_id) : m.display_name;
      if (other == base) ++same;
    }
  }
  // 显示名本身就是模型 ID 时无需重复追加；不同提供方之间由提供方名（必要时含 ID）区分
  const bool dup = same > 1 && base != utf::utf8ToWide(model.model_id);
  const std::wstring name = dup ? base + L" (" + utf::utf8ToWide(model.model_id) + L")" : base;
  return name + L" · " + subagentProviderLabel(groups, group);
}

// 子智能体配置卡文本：显式行高对齐上游表单排版
void renderSubagentText(std::wstring_view text, float size, int weight, el::TokenId color, float line_h,
                        el::Modifier mod = {}) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.weight = weight;
  f.lineHeight = line_h;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color};
  tp.fontSpec = &f;
  el::ui::Text(tp, std::move(mod));
}

// 12px/1.5 三级说明文本
void renderSubagentHint(std::wstring_view text, bool danger = false) {
  if (!text.empty()) {
    renderSubagentText(text, 12.f, 400, danger ? el::Tk::kColorDanger : el::Tk::kColorTextPlaceholder, 18.f,
                       el::Mod().fillMaxWidth());
  }
}

// 提供方头的 ghost 文字按钮（10px，28px 高）
void renderSubagentGhostBtn(std::wstring_view label, const DshPalette& pal, std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(28.f)
          .padding(6.f, 0.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
      el::ui::makeActivatableHandler(std::move(on_click)),
      [&]() { renderSubagentText(label, 10.f, 500, el::Tk::kColorTextPlaceholder, 18.f); },
      el::Color(0u), true);
}

void renderSubagentConfigCard(const std::shared_ptr<AppController>& ctrl,
                              const plugin::PluginRuntimeInfo& p,
                              const DshPalette& pal) {
  el::ui::Key(pluginFormKeyHash("custom_card:subagent"), [&]() {
    auto draft_st = el::ui::UseState(SubagentCardDraft{});
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    int64_t def_depth = 1, def_active = 8;
    for (const auto& f : p.manifest.config_schema) {
      if (f.key == "max_depth" && f.default_value.is_number_integer()) def_depth = f.default_value.get<int64_t>();
      if (f.key == "max_active" && f.default_value.is_number_integer()) def_active = f.default_value.get<int64_t>();
    }
    const int64_t eff_depth = pluginCfgInt(p, "max_depth", def_depth);
    const int64_t eff_active = pluginCfgInt(p, "max_active", def_active);
    const std::string eff_default_model = pluginCfgStr(p, "default_model", "");
    const bool eff_allow_sel = pluginCfgBool(p, "allow_model_selection", false);
    const bool eff_allow_parent = pluginCfgBool(p, "allow_parent_model", false);

    std::set<std::string> committed_models;
    if (p.current_config.is_object() && p.current_config.contains("allowed_models") &&
        p.current_config["allowed_models"].is_array()) {
      for (const auto& m : p.current_config["allowed_models"]) {
        if (m.is_string() && !m.get_ref<const std::string&>().empty()) committed_models.insert(m.get<std::string>());
      }
    }

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.depth_text = std::to_wstring(eff_depth);
      d.active_text = std::to_wstring(eff_active);
      d.default_model = eff_default_model;
      d.allow_model_selection = eff_allow_sel;
      d.allow_parent_model = eff_allow_parent;
      d.selected_models = committed_models;
      d.initial_saved_models.assign(committed_models.begin(), committed_models.end());
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st, def_depth, def_active](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "max_depth") d.depth_text = std::to_wstring(def_depth);
      else if (key == "max_active") d.active_text = std::to_wstring(def_active);
      else if (key == "default_model") d.default_model.clear();
      else if (key == "allow_model_selection") {
        d.allow_model_selection = false;
        d.collapsed_groups.clear();
      }
      else if (key == "allow_parent_model") d.allow_parent_model = false;
      else if (key == "allowed_models") d.selected_models.clear();
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    const bool depth_ok = evaluateStagedIntField(snap.depth_text, 0, 0, false, p, "max_depth", eff_depth, snap.reset_keys, dirty, patch);
    const bool active_ok = evaluateStagedIntField(snap.active_text, 1, 0, false, p, "max_active", eff_active, snap.reset_keys, dirty, patch);
    if (snap.reset_keys.contains("default_model") && isPluginFieldOverridden(p, "default_model")) {
      dirty = true;
      patch["default_model"] = nullptr;
    } else if (snap.default_model != eff_default_model) {
      dirty = true;
      if (snap.default_model.empty()) patch["default_model"] = nullptr;
      else patch["default_model"] = snap.default_model;
    }
    if (snap.reset_keys.contains("allow_model_selection") && isPluginFieldOverridden(p, "allow_model_selection")) {
      dirty = true;
      patch["allow_model_selection"] = nullptr;
    } else if (snap.allow_model_selection != eff_allow_sel) {
      dirty = true;
      patch["allow_model_selection"] = snap.allow_model_selection;
    }
    if (snap.reset_keys.contains("allowed_models") && isPluginFieldOverridden(p, "allowed_models")) {
      dirty = true;
      patch["allowed_models"] = nullptr;
    } else if (snap.selected_models != committed_models) {
      dirty = true;
      patch["allowed_models"] = std::vector<std::string>(snap.selected_models.begin(), snap.selected_models.end());
    }
    // 仅父模型授权开关变化，或初始关闭选择、本次显式开启时写入显式 bool；保存无关字段不触碰该键。
    if (snap.allow_parent_model != eff_allow_parent || (!eff_allow_sel && snap.allow_model_selection)) {
      patch["allow_parent_model"] = snap.allow_parent_model;
    }
    if (snap.allow_parent_model != eff_allow_parent) dirty = true;

    const auto groups = ctrl->modelProviderGroups();
    std::unordered_set<std::string> available_keys;
    for (const auto& g : groups) {
      for (const auto& m : g.models) available_keys.insert(m.provider_id + "/" + m.model_id);
    }
    // 开启选择时，固定默认模型、继承父模型或允许父模型任一存在即构成授权来源；
    // 只有既无默认授权又无手动勾选时才阻止保存，旧配置的空 allowed_models 不再被拦截。
    const bool has_fixed_default = !snap.default_model.empty();
    const bool parent_authorized = snap.default_model.empty() || snap.allow_parent_model;
    const bool model_invalid = snap.allow_model_selection && snap.selected_models.empty() &&
                               !has_fixed_default && !parent_authorized;
    std::vector<std::string> stale_routes;
    std::set<std::string> stale_seen;
    for (const auto& rk : snap.initial_saved_models) {
      if (!available_keys.contains(rk) && stale_seen.insert(rk).second) stale_routes.push_back(rk);
    }
    // 当前草稿默认模型若已不在目录中，也作为锁定的不可用项保留展示
    if (!snap.default_model.empty() && !available_keys.contains(snap.default_model) &&
        stale_seen.insert(snap.default_model).second) {
      stale_routes.push_back(snap.default_model);
    }

    const std::wstring depth_tip(ctrl->tr(
        L"限制 Agent 创建子智能体的递归层级。\n0：禁用子智能体\n1：仅允许主 Agent 创建子智能体\n如果某个工具单独设置了最大递归深度，以该工具的设置为准。",
        L"Limits how many levels of Subagents an Agent can create.\n0: Disable Subagents\n1: Only the main Agent can create Subagents\nIf a tool defines its own maximum recursion depth, that setting takes precedence."));
    const std::wstring active_tip(ctrl->tr(
        L"同一主 Agent 下，所有递归层级同时存活的子智能体总数，主 Agent 不计入。达到上限时，新的启动请求会被拒绝。",
        L"Total live Subagents under the same main Agent, across all recursion levels. The main Agent is excluded. New start requests are rejected when the limit is reached."));
    const std::wstring depth_ph = std::to_wstring(def_depth), active_ph = std::to_wstring(def_active);

    fx.frame(dirty, depth_ok && active_ok && !model_invalid,
             [ctrl, patch]() mutable { ctrl->savePluginConfig("subagent", std::move(patch)); }, [&]() {
      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        // 运行限制小节
        el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 16.f, 0.f, 16.f).gapSize(12.f), [&]() {
          renderSubagentText(ctrl->tr(L"运行限制", L"Limits"), 13.f, 600, el::Tk::kColorTextPrimary, 19.5f);
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(16.f).alignItems(el::Align::Start), [&]() {
            el::ui::Box(el::Mod().growWeight(1.f), [&]() {
              fx.input("max_depth", ctrl->tr(L"最大递归深度", L"Maximum recursion depth"), snap.depth_text, depth_ph,
                       !depth_ok, !depth_ok ? ctrl->tr(L"请输入不小于 0 的整数，或留空恢复默认。", L"Enter a whole number >= 0, or leave blank for default.") : L"",
                       bindStagedField(draft_st, &SubagentCardDraft::depth_text, "max_depth"), depth_tip);
            });
            el::ui::Box(el::Mod().growWeight(1.f), [&]() {
              fx.input("max_active", ctrl->tr(L"子智能体并行数量上限", L"Subagent parallelism limit"), snap.active_text, active_ph,
                       !active_ok, !active_ok ? ctrl->tr(L"请输入不小于 1 的整数，或留空恢复默认。", L"Enter a whole number >= 1, or leave blank for default.") : L"",
                       bindStagedField(draft_st, &SubagentCardDraft::active_text, "max_active"), active_tip);
            });
          });
        });

        // 两个小节之间的 0.5px 发丝线
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

        // 模型选择小节
        el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 16.f, 0.f, 16.f), [&]() {
          renderSubagentText(ctrl->tr(L"模型选择", L"Model selection"), 13.f, 600, el::Tk::kColorTextPrimary, 19.5f);

          // 允许 Agent 选择模型：标题与开关在同一行两端对齐
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f).padding(0.f, 12.f, 0.f, 12.f), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(16.f).alignItems(el::Align::Start), [&]() {
              renderSubagentText(ctrl->tr(L"允许 Agent 为子智能体选择模型", L"Allow agents to choose models for Subagents"),
                                 13.f, 400, el::Tk::kColorTextPrimary, 19.5f, el::Mod().growWeight(1.f));
              if (fx.isOverriddenDraft("allow_model_selection")) {
                renderFieldResetBadge(ctrl, pal, "allow_model_selection", fx.on_reset);
              }
              el::ui::Key(pluginFormKeyHash("pf_sw:allow_model_selection"), [&]() {
                el::ui::SwitchProps sw;
                sw.checked = snap.allow_model_selection;
                sw.onChange = [draft_st](bool next_on) mutable {
                  auto d = draft_st.peek();
                  d.allow_model_selection = next_on;
                  // 关闭时清空折叠状态，重新开启后所有提供方恢复默认展开
                  if (!next_on) d.collapsed_groups.clear();
                  d.reset_keys.erase("allow_model_selection");
                  draft_st.set(std::move(d));
                };
                el::ui::Switch(sw);
              });
            });
            renderSubagentHint(
                snap.allow_model_selection
                    ? ctrl->tr(L"开启后，Agent 可以从下方授权模型中，为每个子智能体选择提供方、模型和推理强度。修改会立即对所有会话生效。",
                               L"When enabled, agents can choose a provider, model, and reasoning effort for each Subagent from the authorized models below. Changes apply immediately to every session.")
                    : ctrl->tr(L"关闭后，子智能体使用配置的默认模型或继承父 Agent 的模型。",
                               L"Subagents use configured defaults or inherit the parent agent's model. Saved model choices are retained."));
          });

          // 默认模型：说明在左，右侧下拉
          static constexpr std::string_view kInheritRoute = "__inherit__";
          std::vector<el::ui::SelectOption> default_opts;
          default_opts.push_back({std::wstring(ctrl->tr(L"与父 Agent 相同", L"Same as parent agent")), L"__inherit__"});
          for (const auto& g : groups) {
            for (const auto& m : g.models) {
              const std::string rk = m.provider_id + "/" + m.model_id;
              default_opts.push_back({subagentModelOptionLabel(groups, g, m), utf::utf8ToWide(rk)});
            }
          }
          // 已保存或草稿中的默认模型不在当前目录时仍需可选项，避免下拉丢失默认选择
          auto append_unavailable_default = [&](const std::string& rk) {
            if (rk.empty() || available_keys.contains(rk)) return;
            const std::wstring value = utf::utf8ToWide(rk);
            for (const auto& opt : default_opts) {
              if (opt.value == value) return;
            }
            default_opts.push_back({value + std::wstring(ctrl->tr(L"（当前不可用）", L" (Currently unavailable)")), value});
          };
          append_unavailable_default(eff_default_model);
          append_unavailable_default(snap.default_model);
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(16.f).alignItems(el::Align::Center), [&]() {
            el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f).padding(0.f, 12.f, 0.f, 12.f), [&]() {
              el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                renderSubagentText(ctrl->tr(L"子智能体默认模型", L"Default Subagent model"), 13.f, 400,
                                   el::Tk::kColorTextPrimary, 19.5f);
                if (fx.isOverriddenDraft("default_model")) {
                  renderFieldResetBadge(ctrl, pal, "default_model", fx.on_reset);
                }
              });
              renderSubagentHint(ctrl->tr(
                  L"父智能体未指定模型时使用此项。",
                  L"Used when an agent starts a Subagent without choosing a model. A delegation tool with its own configured model keeps that model."));
            });
            el::ui::Key(pluginFormKeyHash("pf_sel:default_model"), [&]() {
              el::ui::SelectProps sp;
              sp.options = &default_opts;
              sp.value = utf::utf8ToWide(snap.default_model.empty() ? std::string(kInheritRoute) : snap.default_model);
              sp.onChange = [draft_st](std::wstring v) mutable {
                const std::string key = utf::wideToUtf8(v);
                auto d = draft_st.peek();
                // 切换默认项只改 default_model，不改 selected_models：旧默认项自动恢复其手动勾选状态
                d.default_model = (key == "__inherit__") ? std::string{} : key;
                d.reset_keys.erase("default_model");
                draft_st.set(std::move(d));
              };
              el::ui::Select(sp, el::Mod().fixedWidth(240.f));
            });
          });

          if (snap.allow_model_selection) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
              el::ui::Key(pluginFormKeyHash("subagent:models_panel"), [&]() {
                // 授权模型 fieldset：0.5px 外框 + 280px 高度内可滚动列表
                el::ui::Column(
                    el::Mod().fillMaxWidth().border(pal.border_l4, 0.5f).radius(12.f).padding(10.f).gapSize(6.f),
                    [&]() {
                      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                        renderSubagentText(ctrl->tr(L"Agent 可选择的模型", L"Models agents may choose"), 12.f, 400,
                                           el::Tk::kColorTextSecondary, 18.f, el::Mod().padding(4.f, 0.f));
                        if (fx.isOverriddenDraft("allowed_models")) {
                          renderFieldResetBadge(ctrl, pal, "allowed_models", fx.on_reset);
                        }
                      });
                      (void)renderBoundedScrollContainer(236.f, true, pal.bg_surface, 12.f, 4.f, 0.f, [&]() {
                        // 手动勾选切换：默认项锁定，不进入手动集合；切换默认后旧默认项按这里的手动状态恢复
                        auto manualToggler = [draft_st](std::string rk) {
                          return [draft_st, rk = std::move(rk)](bool next_on) mutable {
                            auto d = draft_st.peek();
                            if (rk == d.default_model) return;
                            if (next_on) d.selected_models.insert(rk);
                            else d.selected_models.erase(rk);
                            d.reset_keys.erase("allowed_models");
                            draft_st.set(std::move(d));
                          };
                        };

                        // 模型行：checkbox + 模型 ID/模型名 + 纯文字状态，整行悬停高亮
                        auto renderRow = [&](const std::string& key_tag, const std::wstring& title,
                                             const std::wstring& secondary, bool checked, bool locked, bool unavailable,
                                             std::function<void(bool)> on_toggle) {
                          el::ui::Key(pluginFormKeyHash(key_tag), [&]() {
                            const std::wstring status =
                                unavailable ? std::wstring(ctrl->tr(L"当前不可用", L"Currently unavailable"))
                                            : (locked ? std::wstring(ctrl->tr(L"默认", L"Default")) : std::wstring{});
                            renderHoverSurface(
                                el::LayoutKind::Row,
                                el::Mod()
                                    .fillMaxWidth()
                                    .padding(6.f, 5.f)
                                    .gapSize(8.f)
                                    .alignItems(el::Align::Center)
                                    .cursorShape(locked ? el::CursorShape::Arrow : el::CursorShape::Hand),
                                el::Color(0u), locked ? el::Color(0u) : pal.bg_hover, 9.f, el::Color(0u), 0.f,
                                el::EventFn{}, [&]() {
                                  el::ui::CheckboxProps cb;
                                  cb.checked = checked;
                                  cb.disabled = locked;
                                  cb.onChange = on_toggle;
                                  el::ui::Checkbox(cb);
                                  el::ui::Row(
                                      el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center).wrapItems(true),
                                      [checked, locked, on_toggle](el::Event& ev) mutable {
                                        if (!locked && ev.type == el::EventType::PointerDown && ev.button == 0) {
                                          on_toggle(!checked);
                                          return true;
                                        }
                                        return false;
                                      },
                                      [&]() {
                                        renderSubagentText(title, 14.f, 400, el::Tk::kColorTextPrimary, 22.f);
                                        if (!secondary.empty()) {
                                          renderSubagentText(secondary, 13.f, 400, el::Tk::kColorTextSecondary, 20.f);
                                        }
                                      });
                                  if (!status.empty()) {
                                    renderSubagentText(status, 11.f, 400, el::Tk::kColorTextPlaceholder, 16.5f);
                                  }
                                },
                                el::Color(0u), false, locked);
                          });
                        };

                        // 父模型授权项独立于提供方分组；默认继承父模型时它即默认项，始终勾选且不可取消
                        const bool inherit_default = snap.default_model.empty();
                        renderRow("sub_parent", std::wstring(ctrl->tr(L"与父 Agent 相同", L"Same as parent agent")), L"",
                                  inherit_default || snap.allow_parent_model, inherit_default, false,
                                  [draft_st, inherit_default](bool next_on) mutable {
                                    if (inherit_default) return;
                                    auto d = draft_st.peek();
                                    d.allow_parent_model = next_on;
                                    draft_st.set(std::move(d));
                                  });

                        // 组间顶部 0.5px 分隔线：上方 4px 间距，下方由组内 padding-top 10px 留白
                        auto renderGroupDivider = [&]() {
                          el::ui::Box(el::Mod()
                                          .fillMaxWidth()
                                          .fixedHeight(0.5f)
                                          .background(pal.border_card)
                                          .margin(el::Edges(0.f, 4.f, 0.f, 0.f)));
                        };

                        for (const auto& g : groups) {
                          if (g.models.empty()) continue;
                          const std::wstring provider_label = subagentProviderLabel(groups, g);
                          const bool collapsed = snap.collapsed_groups.contains(g.provider_id);
                          std::vector<std::string> group_rks;
                          for (const auto& m : g.models) group_rks.push_back(m.provider_id + "/" + m.model_id);
                          el::ui::Key(pluginFormKeyHash("sub_grp:" + g.provider_id), [&]() {
                            el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                              renderGroupDivider();
                              el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 10.f, 0.f, 0.f).gapSize(6.f), [&]() {
                                auto toggleGroup = [draft_st, pid = g.provider_id]() mutable {
                                  auto d = draft_st.peek();
                                  if (!d.collapsed_groups.erase(pid)) d.collapsed_groups.insert(pid);
                                  draft_st.set(std::move(d));
                                };
                                auto setGroupModels = [draft_st, group_rks](bool on) mutable {
                                  auto d = draft_st.peek();
                                  bool changed = false;
                                  for (const auto& rk : group_rks) {
                                    // 全选/全不选只作用于该提供方当前可用且未锁定的模型，默认项与父模型项不参与
                                    if (rk == d.default_model) continue;
                                    if (on) changed = d.selected_models.insert(rk).second || changed;
                                    else changed = (d.selected_models.erase(rk) > 0) || changed;
                                  }
                                  if (changed) d.reset_keys.erase("allowed_models");
                                  draft_st.set(std::move(d));
                                };
                                el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
                                  el::ui::Key(pluginFormKeyHash("sub_grp_head:" + g.provider_id), [&]() {
                                    renderHoverSurface(
                                        el::LayoutKind::Row,
                                        el::Mod()
                                            .fixedHeight(28.f)
                                            .padding(6.f, 0.f)
                                            .gapSize(2.f)
                                            .alignItems(el::Align::Center)
                                            .cursorShape(el::CursorShape::Hand),
                                        el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                                        el::ui::makeActivatableHandler(toggleGroup),
                                        [&]() {
                                          renderSubagentText(provider_label, 11.f, 500, el::Tk::kColorTextPlaceholder, 18.f);
                                          renderDshIcon(collapsed ? DshIcon::ChevronRight : DshIcon::ChevronDown,
                                                        12.f, pal.text_tertiary);
                                        },
                                        pal.bg_active, true);
                                  });
                                  el::ui::Box(el::Mod().growWeight(1.f));
                                  el::ui::Row(el::Mod().alignItems(el::Align::Center), [&]() {
                                    renderSubagentGhostBtn(ctrl->tr(L"全选", L"Select all"), pal,
                                                           [setGroupModels]() mutable { setGroupModels(true); });
                                    el::ui::Box(el::Mod()
                                                    .fixedWidth(0.5f)
                                                    .fixedHeight(12.f)
                                                    .background(pal.border_card));
                                    renderSubagentGhostBtn(ctrl->tr(L"全不选", L"Deselect all"), pal,
                                                           [setGroupModels]() mutable { setGroupModels(false); });
                                  });
                                });
                                if (collapsed) return;
                                for (const auto& m : g.models) {
                                  const std::string rk = m.provider_id + "/" + m.model_id;
                                  const bool locked = (rk == snap.default_model);
                                  const bool checked = locked || snap.selected_models.contains(rk);
                                  const std::wstring title =
                                      m.model_id.empty() ? m.display_name : utf::utf8ToWide(m.model_id);
                                  const std::wstring secondary =
                                      (!m.display_name.empty() && m.display_name != title) ? m.display_name : std::wstring{};
                                  renderRow("sub_cand:" + rk, title, secondary, checked, locked, false, manualToggler(rk));
                                }
                              });
                            });
                          });
                        }

                        if (!stale_routes.empty()) {
                          el::ui::Key(pluginFormKeyHash("sub_grp_stale"), [&]() {
                            el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                              renderGroupDivider();
                              el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 10.f, 0.f, 0.f).gapSize(6.f), [&]() {
                                renderSubagentText(ctrl->tr(L"已保存但当前不可用", L"Saved but currently unavailable"),
                                                   11.f, 500, el::Tk::kColorTextPlaceholder, 18.f,
                                                   el::Mod().padding(6.f, 0.f));
                                for (const auto& rk : stale_routes) {
                                  const bool locked = (rk == snap.default_model);
                                  const bool checked = locked || snap.selected_models.contains(rk);
                                  renderRow("sub_cand:" + rk, utf::utf8ToWide(rk), L"", checked, locked, true,
                                            manualToggler(rk));
                                }
                              });
                            });
                          });
                        }

                        if (groups.empty() && stale_routes.empty()) {
                          el::ui::Box(el::Mod().fillMaxWidth().padding(6.f, 6.f, 6.f, 0.f), [&]() {
                            renderSubagentHint(ctrl->tr(L"当前没有模型提供方公布模型。",
                                                        L"No model provider currently advertises a model."));
                          });
                        }
                      });
                    });
              });
              if (model_invalid) {
                renderSubagentHint(ctrl->tr(L"保存前请至少选择一个模型。", L"Select at least one model before saving."), true);
              }
            });
          }
        });
      });
    });
  });
}

// ---- 2. 网页搜索与获取专属配置卡片 (WebSearchCard) ----
struct WebSearchCardDraft {
  std::string sig;
  std::string search_provider = "auto", search_billing = "auto", fetch_provider = "http", fetch_billing = "auto";
  std::wstring result_count_text = L"10", api_key_draft, base_url_text, max_uses_text = L"5";
  bool clear_saved_key = false;
  std::unordered_set<std::string> reset_keys;
};

std::string normalizeBillingMode(std::string raw) {
  if (raw == "api_key" || raw == "api-key") return "api-key";
  return (raw == "account") ? "account" : "auto";
}

std::wstring_view billingHintText(const std::shared_ptr<AppController>& ctrl, std::string_view mode) {
  if (mode == "account") return ctrl->tr(L"需要先登录 DeepSeek 账号。", L"Requires signing in to DeepSeek.");
  if (mode == "api-key") return ctrl->tr(L"使用「模型」页配置的 API Key，需要先配置。", L"Uses the API key from the Models page; set one first.");
  return ctrl->tr(
      L"跟随当前会话的 DeepSeek 账号或 API Key；会话用其他模型时，优先用 API Key，没有则用已登录账号。",
      L"Follows the conversation's DeepSeek account or API key; with other models, uses the API key first, then the signed-in account.");
}

void renderWebSearchConfigCard(const std::shared_ptr<AppController>& ctrl,
                               const plugin::PluginRuntimeInfo& p,
                               const DshPalette& pal) {
  el::ui::Key(pluginFormKeyHash("custom_card:web-search"), [&]() {
    auto draft_st = el::ui::UseState(WebSearchCardDraft{});
    const bool en = ctrl->isEnglish();
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    std::string eff_sp = pluginCfgStr(p, "search_provider", "auto");
    if (eff_sp != "deepseek-search-api" && eff_sp != "deepseek-official") eff_sp = "auto";
    std::string eff_fp = pluginCfgStr(p, "fetch_provider", "http");
    if (eff_fp != "deepseek-fetch-api") eff_fp = "http";

    const int64_t eff_count = pluginCfgInt(p, "result_count", 10);
    const int64_t eff_max_uses = pluginCfgInt(p, "max_uses", 5);
    const std::string eff_sb = normalizeBillingMode(pluginCfgStr(p, "search_billing", pluginCfgStr(p, "billing", "auto")));
    const std::string eff_fb = normalizeBillingMode(pluginCfgStr(p, "fetch_billing", pluginCfgStr(p, "billing", "auto")));
    const std::string eff_base_url = isPluginFieldOverridden(p, "base_url") && p.user_config["base_url"].is_string()
                                         ? p.user_config["base_url"].get<std::string>()
                                         : std::string{};
    // 服务端搜索凭据引用默认与「模型」页共用 DEEPSEEK_API_KEY，并随 api_key_ref 动态解析
    std::string api_key_ref = trimAsciiCopy(pluginCfgStr(p, "api_key_ref", "DEEPSEEK_API_KEY"));
    if (api_key_ref.empty()) api_key_ref = "DEEPSEEK_API_KEY";

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.search_provider = eff_sp;
      d.result_count_text = std::to_wstring(eff_count);
      d.search_billing = eff_sb;
      d.base_url_text = utf::utf8ToWide(eff_base_url);
      d.max_uses_text = std::to_wstring(eff_max_uses);
      d.fetch_provider = eff_fp;
      d.fetch_billing = eff_fb;
      d.clear_saved_key = false;
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "search_provider") {
        d.search_provider = "auto";
        d.reset_keys.erase("result_count");
        d.reset_keys.erase("search_billing");
        d.reset_keys.erase("base_url");
        d.reset_keys.erase("max_uses");
      } else if (key == "result_count") d.result_count_text = L"10";
      else if (key == "search_billing") d.search_billing = "auto";
      else if (key == "base_url") d.base_url_text.clear();
      else if (key == "max_uses") d.max_uses_text = L"5";
      else if (key == "fetch_provider") {
        d.fetch_provider = "http";
        d.reset_keys.erase("fetch_billing");
      } else if (key == "fetch_billing") d.fetch_billing = "auto";
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    const auto cred_info = ctrl->describeCredentialRef(api_key_ref);
    const bool is_env_key = cred_info.configured && cred_info.source == compat::CredentialSource::ProcessEnv;
    const bool has_managed_key =
        cred_info.configured && cred_info.source == compat::CredentialSource::ManagedFile && !snap.clear_saved_key;

    bool count_ok = true, max_uses_ok = true, config_dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    // 仅提交当前激活提供方所属的 reset_keys，防止切换提供方后误清另一提供方已保存字段
    auto isResetKeyActive = [&](std::string_view rk) -> bool {
      if (rk == "search_provider" || rk == "fetch_provider") return true;
      if (rk == "result_count" || rk == "search_billing") return snap.search_provider == "deepseek-search-api";
      if (rk == "base_url" || rk == "max_uses") return snap.search_provider == "deepseek-official";
      if (rk == "fetch_billing") return snap.fetch_provider == "deepseek-fetch-api";
      return false;
    };
    for (const auto& rk : snap.reset_keys) {
      if (isResetKeyActive(rk) && isPluginFieldOverridden(p, rk)) {
        config_dirty = true;
        patch[rk] = nullptr;
      }
    }
    if (!snap.reset_keys.contains("search_provider") && snap.search_provider != eff_sp) {
      config_dirty = true;
      patch["search_provider"] = snap.search_provider;
    }
    if (!snap.reset_keys.contains("fetch_provider") && snap.fetch_provider != eff_fp) {
      config_dirty = true;
      patch["fetch_provider"] = snap.fetch_provider;
    }

    if (snap.search_provider == "deepseek-search-api") {
      count_ok = evaluateStagedIntField(snap.result_count_text, 1, 50, true, p, "result_count", eff_count, snap.reset_keys, config_dirty, patch);
      if (!snap.reset_keys.contains("search_billing") && snap.search_billing != eff_sb) {
        config_dirty = true;
        patch["search_billing"] = snap.search_billing;
      }
    } else if (snap.search_provider == "deepseek-official") {
      if (!snap.reset_keys.contains("base_url")) {
        const std::string u_trim = trimAsciiCopy(utf::wideToUtf8(snap.base_url_text));
        if (u_trim.empty()) {
          if (isPluginFieldOverridden(p, "base_url")) { config_dirty = true; patch["base_url"] = nullptr; }
        } else if (u_trim != eff_base_url) {
          config_dirty = true;
          patch["base_url"] = u_trim;
        }
      }
      // 仅限制为正整数（>= 1），不设人为上限
      max_uses_ok = evaluateStagedIntField(snap.max_uses_text, 1, 0, false, p, "max_uses", eff_max_uses, snap.reset_keys, config_dirty, patch);
    }
    if (snap.fetch_provider == "deepseek-fetch-api" && !snap.reset_keys.contains("fetch_billing") && snap.fetch_billing != eff_fb) {
      config_dirty = true;
      patch["fetch_billing"] = snap.fetch_billing;
    }

    const std::string key_secret = is_env_key ? std::string{} : trimAsciiCopy(utf::wideToUtf8(snap.api_key_draft));
    const bool key_dirty = !is_env_key && (snap.search_provider == "deepseek-official") && (!key_secret.empty() || snap.clear_saved_key);
    // 当前子面板存在未修复的非法输入时锁定提供方切换，避免绕过校验提交
    const bool search_switch_blocked = !count_ok || !max_uses_ok;

    static const std::vector<el::ui::SelectOption> kSearchZh = {
        {L"自动选择", L"auto"}, {L"DeepSeek Search API", L"deepseek-search-api"}, {L"DeepSeek 服务端搜索", L"deepseek-official"}};
    static const std::vector<el::ui::SelectOption> kSearchEn = {
        {L"Automatic", L"auto"}, {L"DeepSeek Search API", L"deepseek-search-api"}, {L"DeepSeek server-side search", L"deepseek-official"}};
    static const std::vector<el::ui::SelectOption> kFetchZh = {{L"本机直接获取", L"http"}, {L"DeepSeek Fetch API", L"deepseek-fetch-api"}};
    static const std::vector<el::ui::SelectOption> kFetchEn = {{L"Direct fetch", L"http"}, {L"DeepSeek Fetch API", L"deepseek-fetch-api"}};
    static const std::vector<el::ui::SelectOption> kBillZh = {
        {L"自动", L"auto"}, {L"已登录的 DeepSeek 账号", L"account"}, {L"DeepSeek API Key", L"api-key"}};
    static const std::vector<el::ui::SelectOption> kBillEn = {
        {L"Automatic", L"auto"}, {L"Signed-in DeepSeek account", L"account"}, {L"DeepSeek API key", L"api-key"}};

    fx.frame(config_dirty || key_dirty, count_ok && max_uses_ok,
             [ctrl, draft_st, patch, config_dirty, key_dirty, api_key_ref, key_secret, clear_key = snap.clear_saved_key]() mutable {
               if (key_dirty) {
                 if (!key_secret.empty()) ctrl->saveCredentialRef(api_key_ref, key_secret);
                 else if (clear_key) ctrl->unsetCredentialRef(api_key_ref);
               }
               if (config_dirty) ctrl->savePluginConfig("web-search", std::move(patch));
               auto d = draft_st.peek();
               d.api_key_draft.clear();
               d.clear_saved_key = false;
               d.reset_keys.clear();
               draft_st.set(std::move(d));
             }, [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
        renderPluginFormText(ctrl->tr(L"网页搜索", L"Web search"), 14.f, 600, el::Tk::kColorTextPrimary);

        const std::wstring_view sp_hint =
            snap.search_provider == "auto"
                ? ctrl->tr(L"跟随当前会话的模型：DeepSeek 模型使用 DeepSeek 服务端搜索，搜索不按次收费；其他模型使用 DeepSeek Search API。",
                           L"Follows the conversation's model: DeepSeek models use DeepSeek server-side search, which has no per-search charge; other models use DeepSeek Search API.")
                : (snap.search_provider == "deepseek-search-api"
                       ? ctrl->tr(L"通过 DeepSeek Search API 获取结构化网页搜索摘要与引用链接。", L"Retrieve ranked web search snippets and citations via DeepSeek Search API.")
                       : ctrl->tr(L"通过 DeepSeek 服务端 Messages 接口执行内置联网搜索。", L"Run server-side web searches through the DeepSeek Messages endpoint."));
        fx.select("search_provider", ctrl->tr(L"网页搜索提供方", L"Web search provider"),
                  en ? kSearchEn : kSearchZh, snap.search_provider, sp_hint,
                  [draft_st](std::string v) mutable {
                    auto d = draft_st.peek();
                    d.search_provider = std::move(v);
                    d.reset_keys.erase("search_provider");
                    if (d.search_provider != "deepseek-search-api") {
                      d.reset_keys.erase("result_count");
                      d.reset_keys.erase("search_billing");
                    }
                    if (d.search_provider != "deepseek-official") {
                      d.reset_keys.erase("base_url");
                      d.reset_keys.erase("max_uses");
                    }
                    draft_st.set(std::move(d));
                  },
                  false, search_switch_blocked);

        if (snap.search_provider != "deepseek-official") {
          el::ui::Key(pluginFormKeyHash("ws:guide_link"), [&]() {
            el::ui::Row(
                el::Mod().gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                [ctrl, en](el::Event& ev) {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ctrl->openExternalPath(en ? L"https://api-docs.deepseek.com/guides/search"
                                              : L"https://api-docs.deepseek.com/zh-cn/guides/search");
                    return true;
                  }
                  return false;
                },
                [&]() {
                  renderPluginFormText(ctrl->tr(L"网页搜索与获取指南", L"Search & Fetch guide"), 12.f, 400, el::Tk::kColorPrimary);
                  renderDshIcon(DshIcon::ExternalLink, 12.f, pal.accent);
                });
          });
        }

        if (snap.search_provider == "deepseek-search-api") {
          el::ui::Key(pluginFormKeyHash("ws:search_api"), [&]() {
            fx.subPanel(14.f, [&]() {
              fx.input("result_count", ctrl->tr(L"每次搜索结果数", L"Results per search"), snap.result_count_text, L"10", !count_ok,
                       !count_ok ? ctrl->tr(L"请填 1–50 的整数；留空表示使用默认值。", L"Enter an integer from 1 to 50, or leave blank to use the default.")
                                 : ctrl->tr(L"每次搜索返回的结果条数，1–50，默认 10。", L"Results returned per search: 1 to 50, default 10."),
                       bindStagedField(draft_st, &WebSearchCardDraft::result_count_text, "result_count"));
              fx.select("search_billing", ctrl->tr(L"计费方式", L"Billing"), en ? kBillEn : kBillZh,
                        snap.search_billing, billingHintText(ctrl, snap.search_billing),
                        bindStagedField(draft_st, &WebSearchCardDraft::search_billing, "search_billing"));
            });
          });
        } else if (snap.search_provider == "deepseek-official") {
          el::ui::Key(pluginFormKeyHash("ws:official"), [&]() {
            fx.subPanel(14.f, [&]() {
              el::ui::Key(pluginFormKeyHash("ws:official:api_key"), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                  const bool key_configured = cred_info.configured && !snap.clear_saved_key;
                  const std::wstring ref_w = utf::utf8ToWide(api_key_ref);
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    renderModelsFieldLabel(ctrl->tr(L"API Key", L"API key"), pal);
                    renderPluginStatusTag(
                        is_env_key ? ctrl->tr(L"环境变量", L"Env var")
                                   : (key_configured ? ctrl->tr(L"已配置密钥", L"A key is configured")
                                                     : ctrl->tr(L"未配置密钥", L"No key is configured")),
                        key_configured ? PluginTagTone::Success : PluginTagTone::Neutral, pal);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    if (has_managed_key) {
                      el::ui::Key(pluginFormKeyHash("ws:official:clear_key"), [&]() {
                        renderLinkTextBtn(pal, ctrl->tr(L"清除密钥", L"Clear key"), false, {}, [draft_st]() mutable {
                          auto d = draft_st.peek();
                          d.api_key_draft.clear();
                          d.clear_saved_key = true;
                          draft_st.set(std::move(d));
                        });
                      });
                    }
                  });
                  const std::wstring mask_ph =
                      ((is_env_key || has_managed_key) && snap.api_key_draft.empty())
                          ? utf::utf8ToWide(cred_info.masked.empty() ? "••••••••" : cred_info.masked)
                          : (en ? (L"Enter a new key to save (" + ref_w + L")")
                                : (L"输入新密钥以保存（" + ref_w + L"）"));
                  el::ui::InputProps ki;
                  ki.value = is_env_key ? std::wstring{} : snap.api_key_draft;
                  ki.placeholder = mask_ph;
                  ki.password = true;
                  ki.showPassword = !is_env_key && !snap.api_key_draft.empty();
                  ki.disabled = is_env_key;
                  ki.onChange = [draft_st](std::wstring v) mutable {
                    auto d = draft_st.peek();
                    d.api_key_draft = std::move(v);
                    if (!d.api_key_draft.empty()) d.clear_saved_key = false;
                    draft_st.set(std::move(d));
                  };
                  el::ui::Input(ki, el::Mod().fillMaxWidth());
                  const std::wstring key_hint =
                      is_env_key
                          ? std::wstring(ctrl->tr(L"当前由进程环境变量提供，无法在此覆盖。",
                                                  L"Provided by process environment variable (read-only)."))
                          : (en ? (L"Uses the signed-in account on account-model requests; otherwise uses this API key (" + ref_w + L"), shared with the Models page.")
                                : (L"账号模型发起的请求使用已登录账号；其他请求使用此 API Key（" + ref_w + L"），与「模型」页共用。"));
                  renderFieldHint(key_hint);
                });
              });

              fx.input("base_url", ctrl->tr(L"Base URL", L"Base URL"), snap.base_url_text, L"https://api.deepseek.com/anthropic/v1", false,
                       ctrl->tr(L"填写含 API 前缀的地址；留空时使用官方地址；程序追加 /messages。",
                                L"Include the API prefix. Leave blank to use the official address. The provider appends /messages."),
                       bindStagedField(draft_st, &WebSearchCardDraft::base_url_text, "base_url"));

              fx.input("max_uses", ctrl->tr(L"单次请求最多搜索次数", L"Maximum searches per request"), snap.max_uses_text, L"5", !max_uses_ok,
                       !max_uses_ok ? ctrl->tr(L"请输入不小于 1 的整数；留空表示使用默认值。", L"Enter an integer >= 1, or leave blank to use the default.")
                                    : ctrl->tr(L"每次 Messages 请求允许的服务端搜索次数上限，正整数，默认 5。", L"Maximum server-side searches per Messages request: integer >= 1, default 5."),
                       bindStagedField(draft_st, &WebSearchCardDraft::max_uses_text, "max_uses"));
            });
          });
        }
      });

      fx.divider();

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
        renderPluginFormText(ctrl->tr(L"网页获取", L"Web fetch"), 14.f, 600, el::Tk::kColorTextPrimary);

        fx.select("fetch_provider", ctrl->tr(L"网页获取提供方", L"Web fetch provider"), en ? kFetchEn : kFetchZh, snap.fetch_provider,
                  snap.fetch_provider == "deepseek-fetch-api"
                      ? ctrl->tr(L"通过 DeepSeek Fetch API 抓取网页并提取干净的 Markdown 正文；无法访问内网和本机，会产生费用。",
                                 L"Fetch web pages via DeepSeek Fetch API and extract clean Markdown. Cannot reach localhost or private networks; billed per request.")
                      : ctrl->tr(L"免费，由本机直接抓取目标网页，可访问内网和本机；不支持 JS 渲染、登录页与 PDF。",
                                 L"Free direct fetch from this machine; can reach localhost and private networks. Does not support JS-rendered pages, login walls, or PDFs."),
                  [draft_st](std::string v) mutable {
                    auto d = draft_st.peek();
                    d.fetch_provider = std::move(v);
                    d.reset_keys.erase("fetch_provider");
                    if (d.fetch_provider != "deepseek-fetch-api") {
                      d.reset_keys.erase("fetch_billing");
                    }
                    draft_st.set(std::move(d));
                  });

        if (snap.fetch_provider == "deepseek-fetch-api") {
          el::ui::Key(pluginFormKeyHash("ws:fetch"), [&]() {
            fx.subPanel(0.f, [&]() {
              fx.select("fetch_billing", ctrl->tr(L"计费方式", L"Billing"), en ? kBillEn : kBillZh,
                        snap.fetch_billing, billingHintText(ctrl, snap.fetch_billing),
                        bindStagedField(draft_st, &WebSearchCardDraft::fetch_billing, "fetch_billing"));
            });
          });
        }
      });
    });
  });
}

// ---- 3. 思考过程翻译专属配置卡片 (CotTranslationCard) ----
struct CotTranslationDraft {
  std::string sig, provider = "bing";
  std::wstring target_language = L"auto";
  std::unordered_set<std::string> reset_keys;
};

// 校验 BCP-47 语言标签格式：auto 或 [a-zA-Z]{2,8}(-[a-zA-Z0-9]{1,8})*
bool isValidTargetLangCode(std::string_view raw) noexcept {
  if (raw.empty() || raw == "auto") return true;
  size_t pos = 0;
  bool first = true;
  while (pos <= raw.size()) {
    const size_t dash = raw.find('-', pos);
    const std::string_view seg = (dash == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, dash - pos);
    if (first) {
      if (seg.size() < 2 || seg.size() > 8) return false;
      for (unsigned char c : seg) {
        if (!std::isalpha(c)) return false;
      }
      first = false;
    } else {
      if (seg.empty() || seg.size() > 8) return false;
      for (unsigned char c : seg) {
        if (!std::isalnum(c)) return false;
      }
    }
    if (dash == std::string_view::npos) break;
    pos = dash + 1;
  }
  return !first;
}

void renderCotTranslationConfigCard(const std::shared_ptr<AppController>& ctrl,
                                    const plugin::PluginRuntimeInfo& p,
                                    const DshPalette& pal) {
  el::ui::Key(pluginFormKeyHash("custom_card:cot-translation"), [&]() {
    auto draft_st = el::ui::UseState(CotTranslationDraft{});
    const bool en = ctrl->isEnglish();
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    std::string eff_prov = pluginCfgStr(p, "provider", "bing");
    // 旧付费翻译 provider 已退役：展示为共享辅助模型选项，保存后改写为 llm（旧值激活时仍由插件阻断诊断）。
    if (eff_prov == "deepseek-account" || eff_prov == "deepseek-official") eff_prov = "llm";
    if (eff_prov != "bing" && eff_prov != "google" && eff_prov != "llm") {
      eff_prov = "bing";
    }
    const bool lang_over = isPluginFieldOverridden(p, "target_language");
    std::string eff_lang = pluginCfgStr(p, "target_language", "auto");
    if (!lang_over && (eff_lang.empty() || eff_lang == "Simplified Chinese (简体中文)")) eff_lang = "auto";

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.provider = eff_prov;
      d.target_language = utf::utf8ToWide(eff_lang);
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "provider") d.provider = "bing";
      else if (key == "target_language") d.target_language = L"auto";
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    std::vector<el::ui::SelectOption> trans_opts = {
        {en ? L"Bing (free)" : L"Bing (免费)", L"bing"},
        {en ? L"Google (free)" : L"Google (免费)", L"google"},
        {en ? L"Selected model (shared auxiliary)" : L"所选模型（共享辅助模型）", L"llm"},
    };

    const std::string lang_u8 = trimAsciiCopy(utf::wideToUtf8(snap.target_language));
    const bool lang_invalid = !isValidTargetLangCode(lang_u8);
    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    if (snap.reset_keys.contains("provider") && isPluginFieldOverridden(p, "provider")) {
      dirty = true;
      patch["provider"] = nullptr;
    } else if (snap.provider != eff_prov) {
      dirty = true;
      patch["provider"] = snap.provider;
    }
    if (snap.reset_keys.contains("target_language") && lang_over) {
      dirty = true;
      patch["target_language"] = nullptr;
    } else if (lang_u8.empty()) {
      if (lang_over) { dirty = true; patch["target_language"] = nullptr; }
    } else if (!lang_invalid && lang_u8 != eff_lang) {
      dirty = true;
      patch["target_language"] = lang_u8;
    }

    const std::wstring_view prov_hint =
        snap.provider == "llm"
            ? ctrl->tr(L"使用共享辅助模型路由（由 auxiliary-model 与 auxiliary-model-translation 配置决定），每个未缓存片段单独请求。",
                       L"Uses the shared auxiliary model route (configured by auxiliary-model and auxiliary-model-translation) for each uncached fragment.")
            : ctrl->tr(L"Bing 和 Google 翻译无需额外登录或 API key，但匿名接口可能拒绝或限制请求。",
                       L"Bing and Google need no translation login or API key. Their anonymous endpoints may reject or limit requests.");

    fx.frame(dirty, !lang_invalid, [ctrl, patch]() mutable { ctrl->savePluginConfig("cot-translation", std::move(patch)); }, [&]() {
      renderNoticeBanner(pal, ctrl->tr(L"展开的思考内容会发送给所选翻译服务，可能包含私有代码或对话细节。",
                                       L"Expanded reasoning is sent to the selected service. It may contain private code or conversation details."), true);
      fx.select("provider", ctrl->tr(L"翻译服务", L"Translation service"), trans_opts, snap.provider,
                prov_hint, bindStagedField(draft_st, &CotTranslationDraft::provider, "provider"), false);
      fx.input("target_language", ctrl->tr(L"目标语言", L"Target language"), snap.target_language, L"auto", lang_invalid,
               lang_invalid ? ctrl->tr(L"请填写 auto 或语言代码，例如 zh、en、ja。", L"Enter auto or a language code, such as zh, en, or ja.")
                            : ctrl->tr(L"auto 使用界面语言；也可填写语言代码，例如 zh、en、ja。", L"auto follows the UI language; language codes such as zh, en, and ja also work."),
               bindStagedField(draft_st, &CotTranslationDraft::target_language, "target_language"));
    });
  });
}

}  // namespace

bool renderBuiltinPluginCustomConfigCard(const std::shared_ptr<AppController>& ctrl,
                                         const plugin::PluginRuntimeInfo& p,
                                         const DshPalette& pal) {
  if (p.manifest.id == "subagent") { renderSubagentConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "web-search") { renderWebSearchConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "cot-translation") { renderCotTranslationConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "computer-use") { renderCuaPermissionConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "timeline") { renderTimelineConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "voice-input") { renderVoiceInputConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "read-aloud") { renderReadAloudConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "auto-review") { renderAutoReviewConfigCard(ctrl, p, pal); return true; }
  return false;
}

}  // namespace dsh::ui
