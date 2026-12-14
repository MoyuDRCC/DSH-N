#pragma once

#include "ui/views/settings/models_catalog.h"
#include "ui/views/settings/models_editor.h"
#include "ui/widgets/form_controls.h"

#include <memory>
#include <string>

namespace dsh::ui {

// 对齐原版 ApiKeyInput.tsx + ProviderEditor.tsx 的密钥输入区（单框掩码、Backspace 清除、明暗文切换、? 帮助提示）
void renderApiKeyField(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       el::State<ProviderEditorDraft> draft_st,
                       bool is_deepseek,
                       bool is_create_custom,
                       bool protocol_needs_key,
                       const std::wstring& key_error_msg);

// 对齐原版 RetryPolicyEditor.tsx 的完整重试策略编辑器（模式 / 最大重试 / 错误码多选+自定义 / 折叠退避+抖动）
void renderRetryPolicyEditor(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             el::State<ProviderEditorDraft> draft_st,
                             const RetryPolicyDraftValidation& validation,
                             bool show_validation);

// 对齐原版 ModelReasoningEfforts.tsx 的推理等级编辑器（开关 + 档位/API参数值键值对表 + Gemini 四档约束）
void renderModelReasoningEfforts(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 el::State<ProviderEditorDraft> draft_st,
                                 size_t model_idx,
                                 const ProtocolReasoningRule& rule);

// 渲染模型目录列表（5 列对齐网格 + 抓手拖拽/点击重排 + 对齐展开详情 + 在线/内置目录拉取弹窗，实现于 models_list.cpp）
void renderModelCatalogEditor(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<ProviderEditorDraft> draft_st,
                              bool is_deepseek,
                              bool is_custom_declared,
                              bool is_create_custom,
                              const ProtocolReasoningRule& reasoning_rule,
                              bool probe_blocked,
                              const std::wstring& probe_blocked_tip);

}  // namespace dsh::ui
