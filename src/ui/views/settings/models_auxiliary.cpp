#include "ui/views/settings/models_auxiliary.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/i18n_catalog.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace dsh::ui {

namespace {

using Choice = compat::AuxiliaryModelChoice;

constexpr const wchar_t* kDefaultEffortKey = L"__default__";
constexpr const wchar_t* kExactPrefix = L"exact:";

// 每行独立的写状态：Saving 时展示 pending；Failed 的 stale 行冻结并显示 Retry。
struct AuxRowStatus {
  enum class Kind : uint8_t { Saving, Failed };
  Kind kind = Kind::Saving;
  uint64_t seq = 0;
  std::string revision;
  Choice pending_model;
  std::optional<std::string> pending_effort;
  std::wstring message;
  bool stale = false;
};

struct AuxUiState {
  std::string owner;
  std::unordered_map<std::string, AuxRowStatus> rows;
  uint64_t next_seq = 0;
  bool refreshing = false;
  std::string refresh_error;
};

struct RouteRef {
  const AuxiliaryUiModel* model = nullptr;
  const AuxiliaryUiProviderGroup* group = nullptr;
};

struct RowSpec {
  std::string ns;
  std::wstring label;
  const AuxiliaryUiTask* task = nullptr;
  Choice model;
  std::optional<std::string> effort;
  std::string revision;
};

uint64_t auxHash(std::string_view s) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

void auxText(std::wstring_view text, float size, int weight, el::TokenId color, el::Modifier mod = {},
             bool wrap = true, bool one_line = false) {
  el::FontSpec font = el::Tok::font(el::Tk::kFontBase);
  font.size = size;
  font.weight = weight;
  el::ui::TextProps props{std::wstring(text), el::Tk::kFontBase, color};
  props.fontSpec = &font;
  props.wrap = wrap;
  if (one_line) props.maxLines = 1;
  el::ui::Text(props, std::move(mod));
}

std::wstring w(std::string_view utf8) { return utf::utf8ToWide(utf8); }

std::wstring unavailableLabel(const std::shared_ptr<AppController>& ctrl, std::wstring_view value) {
  return std::wstring(ctrl->tr(L"不可用 · ", L"Unavailable · ")) + std::wstring(value);
}

std::wstring defaultNameLabel(const std::shared_ptr<AppController>& ctrl, std::wstring_view name) {
  std::wstring out(ctrl->tr(L"默认（{mode}）", L"Default ({mode})"));
  if (const size_t pos = out.find(L"{mode}"); pos != std::wstring::npos) {
    out.replace(pos, 6, name);
  }
  return out;
}

std::wstring exactKey(std::string_view provider, std::string_view model) {
  return std::wstring(kExactPrefix) + w(provider) + L"\x1f" + w(model);
}

std::wstring choiceKey(const Choice& choice) {
  switch (choice.kind) {
    case compat::AuxiliaryModelChoiceKind::Automatic: return L"automatic";
    case compat::AuxiliaryModelChoiceKind::Primary: return L"primary";
    case compat::AuxiliaryModelChoiceKind::Auxiliary: return L"auxiliary";
    case compat::AuxiliaryModelChoiceKind::Exact: return exactKey(choice.provider, choice.model);
    default: return L"automatic";
  }
}

// 任务行保存的 Default 表示沿用任务声明策略；共享行只展示 Automatic 或精确路由。
Choice effectiveChoice(const AuxiliaryUiTask* task, const Choice& saved) {
  if (!task) {
    if (saved.kind == compat::AuxiliaryModelChoiceKind::Exact) return saved;
    return Choice{compat::AuxiliaryModelChoiceKind::Automatic, {}, {}};
  }
  if (saved.kind == compat::AuxiliaryModelChoiceKind::Exact ||
      saved.kind == compat::AuxiliaryModelChoiceKind::Primary ||
      saved.kind == compat::AuxiliaryModelChoiceKind::Auxiliary) {
    return saved;
  }
  return Choice{task->default_auxiliary ? compat::AuxiliaryModelChoiceKind::Auxiliary
                                        : compat::AuxiliaryModelChoiceKind::Primary, {}, {}};
}

RouteRef findModelRoute(const AuxiliaryUiSnapshot& snapshot, std::string_view provider, std::string_view model) {
  for (const auto& group : snapshot.groups) {
    if (group.id != provider) continue;
    for (const auto& item : group.models) {
      if (item.id == model) return {&item, &group};
    }
  }
  return {};
}

RouteRef previewRoute(const AuxiliaryUiSnapshot& snapshot, const Choice& resolved) {
  switch (resolved.kind) {
    case compat::AuxiliaryModelChoiceKind::Exact:
      return findModelRoute(snapshot, resolved.provider, resolved.model);
    case compat::AuxiliaryModelChoiceKind::Primary:
      return findModelRoute(snapshot, snapshot.primary_default.provider, snapshot.primary_default.model);
    case compat::AuxiliaryModelChoiceKind::Automatic:
      if (snapshot.automatic_kind == AuxiliaryUiSnapshot::AutomaticKind::Route) {
        return findModelRoute(snapshot, snapshot.automatic_provider, snapshot.automatic_model);
      }
      if (snapshot.automatic_kind == AuxiliaryUiSnapshot::AutomaticKind::Primary) {
        return findModelRoute(snapshot, snapshot.primary_default.provider, snapshot.primary_default.model);
      }
      return {};
    default:
      return {};
  }
}

const AuxiliaryUiEffort* findEffort(const std::vector<AuxiliaryUiEffort>& efforts, std::string_view id) {
  for (const auto& effort : efforts) {
    if (effort.id == id) return &effort;
  }
  return nullptr;
}

el::ui::DropdownItem makeMenuItem(std::wstring key, std::wstring label, bool header = false,
                                  bool disabled = false, bool checked = false) {
  el::ui::DropdownItem item;
  item.key = std::move(key);
  item.label = std::move(label);
  item.isHeader = header;
  item.disabled = disabled;
  item.checkable = !header;
  item.checked = checked && !header;
  return item;
}

void renderAuxRow(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                  const AuxiliaryUiSnapshot& snapshot, const RowSpec& spec,
                  el::State<AuxUiState> state) {
  const AuxUiState ui = state.get();
  const auto status_it = ui.rows.find(spec.ns);
  const AuxRowStatus* status = status_it == ui.rows.end() ? nullptr : &status_it->second;
  const bool saving = status && status->kind == AuxRowStatus::Kind::Saving;
  const bool failed_visible = status && status->kind == AuxRowStatus::Kind::Failed &&
                              status->revision == spec.revision;
  const bool pending_applicable = saving && status->revision == spec.revision;
  const Choice model = pending_applicable ? status->pending_model : spec.model;
  const std::optional<std::string> effort =
      pending_applicable ? status->pending_effort : spec.effort;
  const bool writable = snapshot.writable && ui.refresh_error.empty() && !ui.refreshing;
  const bool row_disabled = !writable || saving || (failed_visible && status->stale);

  Choice target = model;
  if (target.kind == compat::AuxiliaryModelChoiceKind::Auxiliary) {
    target = effectiveChoice(nullptr, snapshot.shared_model);
  }
  const RouteRef route = previewRoute(snapshot, target);
  static const std::vector<AuxiliaryUiEffort> kNoEfforts;
  const std::vector<AuxiliaryUiEffort>& efforts = route.model ? route.model->efforts : kNoEfforts;

  // 等级默认标签：lowest 取目标模型首档；inherit 仅在任务选辅助模型时展示共享等级（不支持则标不可用）。
  std::optional<std::string> inherited;
  std::wstring default_label(ctrl->tr(L"默认", L"Default"));
  if (spec.task) {
    if (spec.task->default_lowest) {
      if (!efforts.empty()) default_label = defaultNameLabel(ctrl, w(efforts.front().name));
    } else if (model.kind == compat::AuxiliaryModelChoiceKind::Auxiliary) {
      inherited = snapshot.shared_reasoning_effort;
      if (inherited.has_value()) {
        if (const auto* found = findEffort(efforts, *inherited)) {
          default_label = defaultNameLabel(ctrl, w(found->name));
        } else {
          default_label = unavailableLabel(ctrl, w(*inherited));
        }
      }
    }
  }

  const std::wstring current_model_key = choiceKey(model);
  std::wstring model_label;
  if (model.kind == compat::AuxiliaryModelChoiceKind::Automatic) {
    model_label = ctrl->tr(L"自动", L"Automatic");
  } else if (model.kind == compat::AuxiliaryModelChoiceKind::Auxiliary) {
    model_label = ctrl->tr(L"使用辅助模型", L"Use auxiliary model");
  } else if (model.kind == compat::AuxiliaryModelChoiceKind::Primary) {
    model_label = ctrl->tr(L"使用主模型", L"Use primary model");
  } else {
    const RouteRef current = findModelRoute(snapshot, model.provider, model.model);
    if (current.model) {
      model_label = w(current.model->name) + L" · " + w(current.group->name);
    } else {
      model_label = unavailableLabel(ctrl, w(model.provider) + L"/" + w(model.model));
    }
  }

  std::vector<el::ui::DropdownItem> model_items;
  std::unordered_map<std::wstring, Choice> model_choices;
  auto add_choice = [&](const std::wstring& key, std::wstring label, const Choice& choice,
                        bool disabled = false) {
    model_items.push_back(makeMenuItem(key, std::move(label), false, disabled, key == current_model_key));
    if (!disabled) model_choices[key] = choice;
  };
  if (!spec.task) {
    add_choice(L"automatic", std::wstring(ctrl->tr(L"自动", L"Automatic")),
               Choice{compat::AuxiliaryModelChoiceKind::Automatic, {}, {}});
  } else {
    add_choice(L"auxiliary", std::wstring(ctrl->tr(L"使用辅助模型", L"Use auxiliary model")),
               Choice{compat::AuxiliaryModelChoiceKind::Auxiliary, {}, {}});
    add_choice(L"primary", std::wstring(ctrl->tr(L"使用主模型", L"Use primary model")),
               Choice{compat::AuxiliaryModelChoiceKind::Primary, {}, {}});
  }
  if (model.kind == compat::AuxiliaryModelChoiceKind::Exact && route.model == nullptr) {
    model_items.push_back(makeMenuItem(current_model_key,
        unavailableLabel(ctrl, w(model.provider) + L"/" + w(model.model)), false, true, true));
  }
  for (const auto& group : snapshot.groups) {
    model_items.push_back(makeMenuItem(L"__provider__" + w(group.id), w(group.name), true));
    for (const auto& item : group.models) {
      const std::wstring key = exactKey(group.id, item.id);
      add_choice(key, w(item.name) + L" · " + w(group.name),
                 Choice{compat::AuxiliaryModelChoiceKind::Exact, group.id, item.id});
    }
  }

  const std::wstring current_effort_key = effort.has_value() ? w(*effort) : std::wstring(kDefaultEffortKey);
  std::wstring effort_label = default_label;
  if (effort.has_value()) {
    if (const auto* found = findEffort(efforts, *effort)) effort_label = w(found->name);
    else effort_label = unavailableLabel(ctrl, w(*effort));
  }
  std::vector<el::ui::DropdownItem> effort_items;
  effort_items.push_back(makeMenuItem(L"__reasoning_header__",
      std::wstring(ctrl->tr(L"推理等级", L"Reasoning levels")), true));
  effort_items.push_back(makeMenuItem(kDefaultEffortKey, default_label, false, false, !effort.has_value()));
  if (effort.has_value() && findEffort(efforts, *effort) == nullptr) {
    effort_items.push_back(makeMenuItem(w(*effort), unavailableLabel(ctrl, w(*effort)), false, true, true));
  }
  for (const auto& level : efforts) {
    effort_items.push_back(makeMenuItem(w(level.id), w(level.name), false, false,
        effort.has_value() && *effort == level.id));
  }
  const bool can_select_effort = !efforts.empty() || effort.has_value();

  auto startWrite = [ctrl, state, spec](const Choice& pending_model, std::optional<std::string> pending_effort,
                                        compat::AuxiliaryRowEdit edit) {
    AuxUiState next = state.peek();
    const uint64_t seq = ++next.next_seq;
    AuxRowStatus status;
    status.kind = AuxRowStatus::Kind::Saving;
    status.seq = seq;
    status.revision = spec.revision;
    status.pending_model = pending_model;
    status.pending_effort = std::move(pending_effort);
    next.rows[spec.ns] = status;
    state.set(next);
    const std::wstring conflict_msg(ctrl->tr(L"模型设置已在其他地方更改，请重新加载以查看最新值。",
                                             L"Model settings changed elsewhere. Reload to see the latest values."));
    const std::wstring unconfirmed_msg(ctrl->tr(L"无法确认是否已保存，请重新加载设置后再试。",
                                                L"Could not confirm the change. Reload settings before trying again."));
    ctrl->saveAuxiliaryRowAsync(spec.ns, std::move(edit), spec.revision,
        [state, ns = spec.ns, seq, expected = spec.revision, conflict_msg, unconfirmed_msg](AuxiliaryWriteOutcome outcome) mutable {
          AuxUiState current = state.peek();
          auto it = current.rows.find(ns);
          // 延迟响应只能作用在本请求仍拥有该行状态时，不能盖过更新的 revision 或刷新后的状态。
          if (it == current.rows.end() || it->second.seq != seq ||
              it->second.kind != AuxRowStatus::Kind::Saving) {
            return;
          }
          if (outcome.kind == AuxiliaryWriteKind::Written) {
            current.rows.erase(ns);
          } else {
            AuxRowStatus failed;
            failed.kind = AuxRowStatus::Kind::Failed;
            failed.seq = seq;
            failed.revision = expected;
            if (outcome.kind == AuxiliaryWriteKind::Refused) {
              failed.message = w(outcome.message);
              failed.stale = false;
            } else {
              failed.message = outcome.kind == AuxiliaryWriteKind::Conflict ? conflict_msg : unconfirmed_msg;
              failed.stale = true;
            }
            current.rows[ns] = std::move(failed);
          }
          state.set(current);
        });
  };

  // 两个菜单分离创建，避免触发器文案借用错误变量。
  auto renderModelMenu = [&]() {
    el::ui::DropdownProps dp;
    dp.items = &model_items;
    dp.placement = el::Placement::BelowStart;
    dp.minWidth = 225.f;
    dp.disabled = row_disabled;
    // 菜单回调会存活到本次渲染之后，键集与当前值必须按值持有，不能引用栈上的局部变量。
    dp.onCommand = [startWrite, current_model_key, choices = model_choices](std::wstring key) {
      if (key == current_model_key) return;
      const auto it = choices.find(key);
      if (it == choices.end()) return;
      const Choice next = it->second;
      compat::AuxiliaryRowEdit edit;
      edit.model = next;
      edit.clear_reasoning_effort = true;
      startWrite(next, std::nullopt, std::move(edit));
    };
    el::ui::Dropdown(dp, [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(34.f).padding(10.f, 0.f).gapSize(6.f)
                      .alignItems(el::Align::Center).background(pal.bg_surface).border(pal.border_card, 1.f)
                      .radius(8.f).opacity(row_disabled ? 0.55f : 1.f)
                      .cursorShape(row_disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
                  [&]() {
                    auxText(model_label, 12.5f, 400, el::Tk::kColorTextPrimary,
                            el::Mod().growWeight(1.f), false, true);
                    renderDshIcon(DshIcon::ChevronDown, 12.f, pal.text_tertiary);
                  });
    }, el::Mod().fixedWidth(236.f));
  };
  auto renderEffortMenu = [&]() {
    el::ui::DropdownProps dp;
    dp.items = &effort_items;
    dp.placement = el::Placement::BelowEnd;
    dp.minWidth = 170.f;
    dp.disabled = row_disabled || !can_select_effort;
    dp.onCommand = [startWrite, current_effort_key, model](std::wstring key) {
      if (key == current_effort_key) return;
      const std::string selected = key == kDefaultEffortKey ? std::string{} : utf::wideToUtf8(key);
      compat::AuxiliaryRowEdit edit;
      if (selected.empty()) edit.clear_reasoning_effort = true;
      else edit.reasoning_effort = selected;
      startWrite(model, selected.empty() ? std::nullopt : std::optional<std::string>(selected), std::move(edit));
    };
    el::ui::Dropdown(dp, [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(34.f).padding(10.f, 0.f).gapSize(6.f)
                      .alignItems(el::Align::Center).background(pal.bg_surface).border(pal.border_card, 1.f)
                      .radius(8.f).opacity((row_disabled || !can_select_effort) ? 0.55f : 1.f)
                      .cursorShape((row_disabled || !can_select_effort) ? el::CursorShape::NotAllowed
                                                                         : el::CursorShape::Hand),
                  [&]() {
                    auxText(effort_label, 13.f, 400, el::Tk::kColorTextPrimary,
                            el::Mod().growWeight(1.f), false, true);
                    renderDshIcon(DshIcon::ChevronDown, 12.f, pal.text_tertiary);
                  });
    }, el::Mod().fixedWidth(135.f));
  };

  el::ui::Key(auxHash("aux_row:" + spec.ns), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center).wrapItems(true),
                  [&]() {
                    auxText(spec.label, 12.5f, 500, el::Tk::kColorTextPrimary,
                            el::Mod().fixedWidth(142.f), false, true);
                    renderModelMenu();
                    renderEffortMenu();
                  });
      if (!spec.task && model.kind == compat::AuxiliaryModelChoiceKind::Automatic) {
        auxText(ctrl->tr(L"按配置顺序选择第一个可用的模型。如果都不可用，就使用主模型。",
                         L"Automatic follows the profile order and uses the primary model if none are available."),
                12.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
      }
    });
  });
}

void renderAuxBlock(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                    const AuxiliaryUiSnapshot& snapshot, const std::vector<RowSpec>& rows,
                    el::State<AuxUiState> state, bool plugin_page) {
  const AuxUiState ui = state.get();
  const bool writing = std::any_of(ui.rows.begin(), ui.rows.end(), [](const auto& entry) {
    return entry.second.kind == AuxRowStatus::Kind::Saving;
  });
  const std::string error = !snapshot.error.empty() ? snapshot.error
                            : (!snapshot.catalog_error.empty() ? snapshot.catalog_error : ui.refresh_error);
  const bool retry_disabled = writing || ui.refreshing;
  auto retry = [ctrl, state, retry_disabled]() {
    if (retry_disabled) return;
    AuxUiState next = state.peek();
    if (next.refreshing) return;
    next.refreshing = true;
    next.refresh_error.clear();
    state.set(next);
    const std::string err = ctrl->reloadAuxiliary();
    AuxUiState done = state.peek();
    done.refreshing = false;
    if (err.empty()) {
      done.rows.clear();
    } else {
      done.refresh_error = err;
    }
    state.set(done);
  };

  el::ui::Column(el::Mod().fillMaxWidth().background(pal.bg_elevated).border(pal.border_l4, 0.5f)
                      .radius(20.f).padding(16.f, 14.f).gapSize(12.f), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      auxText(plugin_page ? ctrl->tr(L"模型", L"Models") : ctrl->tr(L"辅助模型", L"Auxiliary models"),
              14.f, 500, el::Tk::kColorTextPrimary);
      auxText(plugin_page
                  ? ctrl->tr(L"辅助模型在「设置 → 模型」中指定。主模型按默认主模型的推理等级预览；实际模型不支持所选等级时，任务会失败。",
                             L"Set the auxiliary model in Settings → Models. The primary model previews the default model’s levels. Choosing an unsupported level stops the task.")
                  : ctrl->tr(L"辅助模型用于生成会话标题、自动审查等任务。你可以在对应插件的设置里为某项任务单独选模型。",
                             L"Auxiliary models handle tasks like naming conversations and running automatic reviews. To choose a model for one task, open its plugin settings."),
              12.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
    });
    if (!error.empty()) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
        auxText(error.empty() ? std::wstring{} : w(error), 12.f, 400, el::Tk::kColorDanger,
                el::Mod().growWeight(1.f));
        renderSecondaryOutlineBtn(pal, ctrl->tr(L"重试", L"Retry"), true, retry_disabled, retry);
      });
      return;
    }
    for (const auto& row : rows) renderAuxRow(ctrl, pal, snapshot, row, state);
    if (writing) {
      auxText(ctrl->tr(L"保存中…", L"Applying…"), 12.f, 400, el::Tk::kColorTextPlaceholder,
              el::Mod().fillMaxWidth());
    }
    if (plugin_page) {
      bool history_notice = false;
      bool full_access_notice = false;
      bool session_log_notice = false;
      for (const auto& row : rows) {
        if (!row.task) continue;
        history_notice |= row.task->notice == "history";
        full_access_notice |= row.task->notice == "fullAccess";
        session_log_notice |= row.task->notice == "sessionLog";
      }
      if (history_notice) {
        auxText(ctrl->tr(L"时间线可能将对话历史发给其他提供方。",
                         L"Timeline may send conversation history to another provider."),
                12.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
      }
      if (full_access_notice) {
        auxText(ctrl->tr(L"该模型可以批准具有完全访问权限的工具调用。",
                         L"This model can approve tool calls with full access."),
                12.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
      }
      if (session_log_notice) {
        auxText(ctrl->tr(L"生成标题时，请求可能发给其他提供方。开启会话日志上传后，DeepSeek 还可能收到会话事件和环境信息。",
                         L"Title requests can go to another provider. With session log upload on, DeepSeek may also receive session events and environment details."),
                12.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
      }
    }
    const AuxUiState current = state.get();
    for (const auto& row : rows) {
      const auto it = current.rows.find(row.ns);
      if (it == current.rows.end()) continue;
      const AuxRowStatus& status = it->second;
      if (status.kind != AuxRowStatus::Kind::Failed || status.revision != row.revision) continue;
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
        std::wstring text = rows.size() > 1 ? row.label + L" · " + status.message : status.message;
        auxText(text, 12.f, 400, el::Tk::kColorDanger, el::Mod().growWeight(1.f));
        renderSecondaryOutlineBtn(pal, ctrl->tr(L"重试", L"Retry"), true, retry_disabled, retry);
      });
    }
    if (!snapshot.writable && error.empty()) {
      auxText(ctrl->tr(L"当前部署的设置文档为只读。", L"The settings document is read-only in this deployment."),
              12.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
    }
  });
}

void resetStateOwner(el::State<AuxUiState> state, const std::string& owner) {
  AuxUiState current = state.peek();
  if (current.owner == owner) return;
  AuxUiState fresh;
  fresh.owner = owner;
  state.set(std::move(fresh));
}

}  // namespace

void renderModelsAuxiliarySection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const AuxiliaryUiSnapshot snapshot = ctrl->auxiliaryUiSnapshot();
  if (!snapshot.available) return;
  el::ui::Key(auxHash("models_auxiliary:shared"), [&]() {
    auto state = el::ui::UseState(AuxUiState{});
    resetStateOwner(state, "models");
    RowSpec row;
    row.ns = "auxiliary-model";
    row.label = ctrl->tr(L"默认辅助模型", L"Default auxiliary model");
    row.model = effectiveChoice(nullptr, snapshot.shared_model);
    row.effort = snapshot.shared_reasoning_effort;
    row.revision = snapshot.shared_revision;
    renderAuxBlock(ctrl, pal, snapshot, {row}, state, false);
  });
}

void renderPluginAuxiliarySection(const std::shared_ptr<AppController>& ctrl,
                                  const plugin::PluginRuntimeInfo& plugin,
                                  const DshPalette& pal) {
  const AuxiliaryUiSnapshot snapshot = ctrl->auxiliaryUiSnapshot();
  if (!snapshot.available) return;
  el::ui::Key(auxHash("plugin_auxiliary:" + plugin.manifest.id), [&]() {
    auto state = el::ui::UseState(AuxUiState{});
    const std::string owner = "plugin:" + plugin.manifest.id;
    resetStateOwner(state, owner);
    std::vector<RowSpec> rows;
    if (plugin.enabled_intent) {
      for (const auto& task : snapshot.tasks) {
        if (task.owner_plugin != plugin.manifest.id || task.ns.empty()) continue;
        RowSpec row;
        row.ns = task.ns;
        row.label = translateUtf8Pair(task.label_zh, task.label_en);
        row.task = &task;
        row.model = effectiveChoice(&task, task.model);
        row.effort = task.reasoning_effort;
        row.revision = task.revision;
        rows.push_back(std::move(row));
      }
    }
    if (rows.empty()) {
      // 插件被禁用或不再声明任务时丢弃旧失败态与待刷新错误，重新启用后从干净状态开始。
      AuxUiState current = state.peek();
      if (!current.rows.empty() || !current.refresh_error.empty() || current.refreshing) {
        AuxUiState fresh;
        fresh.owner = owner;
        state.set(std::move(fresh));
      }
      return;
    }
    renderAuxBlock(ctrl, pal, snapshot, rows, state, true);
  });
}

}  // namespace dsh::ui
