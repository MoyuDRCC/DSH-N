#pragma once

#include "agent/tool.h"
#include "ui/model/chat_models.h"
#include "ui/model/model_i18n.h"

#include <nlohmann/json.hpp>

#include <array>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

// 15 类工作步骤语义分类（Thinking + 13 类工具 + Context）
enum class ProcessActivityCategory : uint8_t {
  Thinking = 0,
  Read,
  ReadImage,
  Search,
  Write,
  Edit,
  Commands,
  Code,
  WebSearch,
  WebFetch,
  Subagents,
  Plan,
  Questions,
  Tools,
  Context,
};

// 按 call_id O(1) 去重（含递归 PTC sub_calls），按频次降序并保留首次出现顺序
struct ProcessActivityCounts {
  static constexpr size_t kCategoryCount = 15;
  std::array<int, kCategoryCount> counts{};
  std::array<int, kCategoryCount> first_order{};
  int next_order = 1;
  int context_blocks = 0;
  int non_context_blocks = 0;
  std::unordered_set<std::string> seen_call_ids;

  static ProcessActivityCategory classifyTool(std::wstring_view tool_name);
  static ToolVariant classifyToolVariant(std::string_view tool_name);
  static std::wstring formatLiveVerb(ProcessActivityCategory cat, bool english, const TrFn& tr = {});
  static std::wstring formatPrepareVerb(ProcessActivityCategory cat, bool english, const TrFn& tr = {});
  std::wstring formatThinkingNext(bool english, const TrFn& tr = {}) const;

  void addThinking();
  void addContext();
  void addToolCall(const ChatDisplayItem& item);
  void addSubCall(const ToolSubCallView& sc);

  ProcessActivityCategory primaryCategory() const;
  std::wstring formatSummary(bool english, const TrFn& tr = {}) const;

private:
  bool recordCategory(ProcessActivityCategory cat, std::string_view call_id);
};

struct ToolDiffRecord {
  std::string file_path;
  std::string old_text;
  std::string new_text;
};

// 解析 apply_patch 正文中的目标文件列表（供顶层补丁行与 PTC 子调用共用）
void parseApplyPatchFileLinks(std::string_view patch_text,
                              std::string_view workspace_utf8,
                              std::vector<ToolPatchFileLink>& out_links);

// 解析工具调用参数、执行结果与元数据，填充富卡片模型并汇总本轮文件变更与交付物
class ToolCardProjector {
public:
  static void populateToolItem(const std::string& name,
                               const std::string& raw_args,
                               const std::string& call_id,
                               std::string_view workspace_utf8,
                               bool english,
                               const agent::ToolRegistry* registry,
                               const std::vector<ToolDiffRecord>* recorded_diffs,
                               const nlohmann::json* recorded_meta,
                               ChatDisplayItem& item,
                               std::vector<TodoItemView>& session_todos,
                              std::vector<DeliverableFileItem>& turn_deliverables,
                               std::map<std::wstring, ChangedFileEntry>& turn_changed_files,
                               const TrFn& tr = {});

  static void attachToolResult(const std::string& output_utf8,
                               bool is_error,
                               const nlohmann::json* result_meta,
                               std::string_view workspace_utf8,
                               ChatDisplayItem& item);

  static void attachQuestionAnswers(const nlohmann::json& answer_data,
                                    ChatDisplayItem& item);
};

}  // namespace dsh::ui
