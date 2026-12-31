#pragma once

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/widgets/view_common.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// Auto 权限确认弹窗的权限选择器与命令面板两处入口共用同一套上游文案和有效审查模型解析，避免双份漂移。

inline std::wstring_view autoPermissionConfirmTitle(const AppController& ctrl) {
  return ctrl.tr(L"确认启用自动权限（实验）？", L"Enable Auto permission (experimental)?");
}

inline std::wstring_view autoPermissionConfirmDescription(const AppController& ctrl) {
  return ctrl.tr(
      L"开启自动模式后，模型发出的命令不会向你请求确认，而是先由独立的模型审查并自动拦截危险操作，通过的命令会直接执行。自动审查并非万无一失，仍可能漏掉危险操作。",
      L"With Auto mode enabled, commands from the model run without asking for your confirmation. Instead, a separate model reviews them first and automatically blocks dangerous ones, while allowed commands run directly. Automated review isn’t foolproof and can still miss unsafe actions.");
}

inline std::wstring_view autoPermissionConfirmCost(const AppController& ctrl) {
  return ctrl.tr(L"使用与对话相同的模型会增加 30%–40% 的 token 花销",
                 L"Using the same model as the conversation adds 30–40% in token costs");
}

inline std::wstring_view autoPermissionConfirmAck(const AppController& ctrl) {
  return ctrl.tr(L"我已了解这些风险，并愿意继续", L"I understand these risks and want to continue");
}

inline std::wstring_view autoPermissionConfirmEnable(const AppController& ctrl) {
  return ctrl.tr(L"启用自动模式", L"Enable Auto");
}

// 审查模型目录名；目录缺失或名为空时回退模型 id。
inline std::wstring autoPermissionModelName(const AuxiliaryUiSnapshot& snap, const std::string& provider,
                                            const std::string& model) {
  for (const auto& group : snap.groups) {
    if (group.id != provider) continue;
    for (const auto& entry : group.models) {
      if (entry.id == model) return utf::utf8ToWide(entry.name.empty() ? model : entry.name);
    }
  }
  return utf::utf8ToWide(model);
}

// 按 resolve("auto-review", 会话模型) 的同一优先级计算当前会话的有效审查模型；设置快照未就绪时返回 false 隐藏整行。
inline bool autoPermissionReviewModelLabel(const AppController& ctrl, std::wstring* out) {
  const AuxiliaryUiSnapshot snap = ctrl.auxiliaryUiSnapshot();
  if (!snap.available || !snap.error.empty()) return false;
  using ChoiceKind = compat::AuxiliaryModelChoiceKind;
  auto session_model = [&]() { *out = std::wstring(ctrl.tr(L"与对话相同", L"Same as conversation")); };
  auto default_auxiliary = [&]() {
    *out = std::wstring(ctrl.tr(L"默认辅助模型", L"Default auxiliary model"));
  };
  // auto-review 任务默认跟随会话模型；任务显式选择时才改用 auxiliary / 指定路由
  ChoiceKind source = ChoiceKind::Primary;
  const compat::AuxiliaryModelChoice* task_choice = nullptr;
  for (const auto& task : snap.tasks) {
    if (task.id == "auto-review") { task_choice = &task.model; break; }
  }
  if (task_choice && (task_choice->kind == ChoiceKind::Primary || task_choice->kind == ChoiceKind::Auxiliary ||
                      task_choice->kind == ChoiceKind::Exact)) {
    source = task_choice->kind;
  }
  if (source == ChoiceKind::Primary) {
    session_model();
    return true;
  }
  if (source == ChoiceKind::Exact) {
    if (task_choice && !task_choice->provider.empty() && !task_choice->model.empty()) {
      *out = autoPermissionModelName(snap, task_choice->provider, task_choice->model);
    } else {
      session_model();
    }
    return true;
  }
  // 任务选 auxiliary：共享行显式路由优先，其余按 Automatic 落点（路由 / 回退主模型 / 不可用）展示
  const auto& shared = snap.shared_model;
  if (shared.kind == ChoiceKind::Exact) {
    if (!shared.provider.empty() && !shared.model.empty()) {
      *out = autoPermissionModelName(snap, shared.provider, shared.model);
    } else {
      session_model();
    }
    return true;
  }
  if (shared.kind == ChoiceKind::Primary) {
    session_model();
    return true;
  }
  // 目录不可用时自动选择无法解析，按上游显示默认辅助模型
  if (!snap.catalog_error.empty()) {
    default_auxiliary();
    return true;
  }
  switch (snap.automatic_kind) {
    case AuxiliaryUiSnapshot::AutomaticKind::Route:
      *out = autoPermissionModelName(snap, snap.automatic_provider, snap.automatic_model);
      return true;
    case AuxiliaryUiSnapshot::AutomaticKind::Primary:
      session_model();
      return true;
    case AuxiliaryUiSnapshot::AutomaticKind::Blocked:
      default_auxiliary();
      return true;
  }
  default_auxiliary();
  return true;
}

// 渲染 Auto 确认正文：说明、审查模型行（含前往设置）、成本提示与风险勾选；两处入口共用。
inline void renderAutoPermissionConfirmContent(const std::shared_ptr<AppController>& ctrl,
                                               bool ack,
                                               std::function<void(bool)> on_ack,
                                               std::function<void()> on_open_settings) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    el::ui::Text(el::ui::TextProps{autoPermissionConfirmDescription(*ctrl), el::Tk::kFontBase,
                                   el::Tk::kColorTextSecondary},
                 el::Mod().fillMaxWidth());
    std::wstring model_label;
    if (autoPermissionReviewModelLabel(*ctrl, &model_label)) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
        el::ui::Row(el::Mod().growWeight(1.f).gapSize(4.f).alignItems(el::Align::Center), [&]() {
          el::ui::Text(el::ui::TextProps{ctrl->tr(L"审查模型：", L"Review model:"), el::Tk::kFontBase,
                                         el::Tk::kColorTextSecondary});
          el::ui::Text(el::ui::TextProps{model_label, el::Tk::kFontBase, el::Tk::kColorTextRegular});
        });
        if (on_open_settings) {
          el::ui::ButtonProps settings_btn;
          settings_btn.label = ctrl->tr(L"前往设置", L"Open settings");
          settings_btn.type = el::ui::ButtonType::Text;
          settings_btn.size = el::ControlSize::Sm;
          settings_btn.onClick = std::move(on_open_settings);
          el::ui::Button(settings_btn);
        }
      });
    }
    el::ui::Text(el::ui::TextProps{autoPermissionConfirmCost(*ctrl), el::Tk::kFontBase,
                                   el::Tk::kColorTextSecondary},
                 el::Mod().fillMaxWidth());
    el::ui::CheckboxProps ck;
    ck.checked = ack;
    ck.label = autoPermissionConfirmAck(*ctrl);
    ck.onChange = std::move(on_ack);
    el::ui::Checkbox(ck);
  });
}

}  // namespace dsh::ui
