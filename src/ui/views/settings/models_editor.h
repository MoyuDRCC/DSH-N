#pragma once

#include "compat/config_store.h"
#include "el/ui.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/settings/models_catalog.h"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {

// 单个展开编辑器或新建面板草稿状态（支持第三方目录与自定义 API 各自独立保活）
struct ProviderEditorDraft {
  std::string target_id;  // "deepseek-official" | existing provider_id | "__add__"
  bool add_is_custom = false;
  std::string catalog_choice_id = "openai";

  std::wstring route_id;
  std::wstring display_name;
  std::wstring protocol = L"openai-completions";
  std::wstring base_url;
  std::string key_ref;
  std::wstring key_input;
  bool clear_saved_key = false;

  bool customized_open = false;

  // 重试策略草稿（模式 / 最大重试 / 错误码多选+自定义 / 折叠退避+抖动）
  std::wstring retry_mode;  // L"" (默认) | L"normal" | L"always"
  std::wstring retry_max_retries_text;
  std::vector<std::string> retry_selected_codes;
  bool retry_codes_customized = false;
  std::wstring retry_custom_code_input;
  std::vector<std::string> retry_added_codes;
  bool retry_backoff_open = false;
  std::wstring retry_initial_delay_text;
  std::wstring retry_max_delay_text;
  std::wstring retry_jitter_text;

  // 模型目录草稿（保留容量原始输入文本与稳定行 UID，避免键入吞字及拖拽排序错位）
  bool models_overridden = false;
  std::vector<compat::ModelDefinition> models;
  std::vector<std::pair<std::wstring, std::wstring>> model_capacity_texts;  // (contextWindow, maxTokens)
  std::vector<uint64_t> model_row_uids;
  uint64_t next_model_row_uid = 1u;
  std::vector<std::vector<uint64_t>> model_effort_uids;
  uint64_t next_effort_row_uid = 1u;
  int expanded_model_idx = -1;
  int drag_source_idx = -1;
  int drag_target_idx = -1;
  bool drag_drop_after = false;
  bool drag_active = false;
  float drag_start_y = 0.f;

  std::wstring error_msg;

  // 在线模型探测弹窗状态
  uint64_t fetch_req_gen = 0;
  bool fetching_models = false;
  bool fetch_modal_open = false;
  std::wstring fetch_search;
  std::vector<compat::ModelDefinition> candidates;
  std::unordered_set<std::string> picked_ids;
};

ProviderEditorDraft makeDraftFromProvider(const compat::ModelRouteProfile& p);
ProviderEditorDraft makeDraftForDeepSeek(const compat::NativeUiConfig& cfg);
void syncDraftCapacityTexts(ProviderEditorDraft& d);

// 校验并转换重试策略草稿（返回错误详情及输出配置）
RetryPolicyDraftValidation evaluateRetryPolicyDraft(const ProviderEditorDraft& d,
                                                    const ModelTranslationFn& tr,
                                                    compat::RetryPolicyConfig* out_cfg = nullptr);
RetryPolicyDraftValidation evaluateRetryPolicyDraft(const ProviderEditorDraft& d,
                                                    bool is_english,
                                                    compat::RetryPolicyConfig* out_cfg = nullptr);

// 渲染展开的提供商配置面板（含单列垂直表单、四协议、密钥掩码、重试策略、模型目录与在线探测弹窗）
void renderProviderEditorBody(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<ProviderEditorDraft> draft_st,
                              el::State<std::string> open_editor_id,
                              el::State<std::wstring> saved_banner,
                              bool is_deepseek,
                              bool is_custom_declared,
                              bool is_create_mode,
                              bool nested_in_card = false,
                              bool show_editor_title = false,
                              std::function<void()> on_close_override = {});

}  // namespace dsh::ui
