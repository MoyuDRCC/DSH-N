#pragma once

#include "compat/session_types.h"
#include "ui/model/chat_models.h"
#include "ui/model/model_i18n.h"
#include "ui/model/trajectory_projector.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

// 聚合 PTC 程序模式下的 tool/ptc-dispatch-start 与 tool/ptc-dispatch 非表面事件：
// - 为外层 run_code 卡片填充结构化 sub_calls 树与代码描述
// - 向三级 Trajectory 台账同步写入 SubTool 节点
// - 提取脚本内 todo_write 更新的任务清单
class PtcSubCallAggregator {
public:
  bool feed(const compat::SessionEvent& ev,
            std::string_view workspace_utf8,
            bool english,
            int cur_turn,
            int cur_step,
            TrajectoryProjector* traj,
            std::vector<TodoItemView>& todos);

  void attachToRunCodeItem(const std::string& call_id,
                           const std::string& raw_args,
                           bool english,
                           ChatDisplayItem& item,
                           const TrFn& tr = {}) const;

  // 父级 run_code 结束或轮次中断时，结算名下仍悬挂的运行中子调用，避免历史子调用误标 running
  void settleParent(const std::string& root_call_id);
  void settleAllRunning();
  void eraseParent(const std::string& root_call_id);
  void clear();

  const std::vector<TodoItemView>& latestTodos() const noexcept { return latest_ptc_todos_; }

private:
  struct SubCallEntry {
    std::string sub_call_id;
    std::string name;
    std::string summary;
    std::string file_path;
    std::string args_utf8;
    std::string output_utf8;
    std::string tool_meta_json;
    std::string image_attachment_id;
    std::vector<ToolImageRef> tool_images;
    bool image_card_valid = false;
    std::string card_type;
    std::wstring summary_suffix;
    std::vector<ToolPatchFileLink> patch_files;
    bool file_link = false;
    bool running = true;
    bool is_error = false;
    bool interrupted = false;
    size_t traj_idx = SIZE_MAX;
  };

  std::unordered_map<std::string, std::vector<SubCallEntry>> by_parent_;
  std::unordered_map<std::string, std::pair<std::string, size_t>> index_by_sub_id_;
  std::vector<TodoItemView> latest_ptc_todos_;
};

}  // namespace dsh::ui
