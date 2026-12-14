#pragma once

#include "plugin/services/observability_services.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::timeline_detail {

// 工作控制请求确认等待窗口（2 分钟，超时后允许用户显式重试，对齐原版 controls.ts CONTROL_WAIT_MS）
inline constexpr int64_t kControlWaitMs = 2LL * 60LL * 1000LL;

// 公共文本裁剪与原版 annotationId 格式校验（UUID 或 ^note-[0-9a-f]{16}$）
std::string trimAscii(std::string_view s);
bool isValidAnnotationId(std::string_view id) noexcept;
std::string normalizeStatus(std::string_view raw);

// 单一事实源：一次性计算多级任务树的加权进度、非 done 组节点 0.9999 钳位、四态分项与子树继承优先级
void recomputeTreeMetrics(TimelineTreeView& tree);

// 工作控制状态机辅助（对齐原版 controls.ts）
bool sameControlTarget(const TimelineAnnotationEntry& a,
                       std::string_view kind,
                       std::string_view tree_id,
                       std::string_view task_id);

bool controlTargetsOverlap(std::string_view left_kind,
                           std::string_view left_tree,
                           std::string_view left_task,
                           std::string_view right_kind,
                           std::string_view right_tree,
                           std::string_view right_task,
                           const std::vector<TimelineTreeView>& trees);

const TimelineAnnotationEntry* findLatestControl(const std::vector<TimelineAnnotationEntry>& annotations,
                                                 std::string_view kind,
                                                 std::string_view tree_id,
                                                 std::string_view task_id);

const TimelineAnnotationEntry* findPendingControl(const std::vector<TimelineAnnotationEntry>& annotations,
                                                  std::string_view kind,
                                                  std::string_view tree_id,
                                                  std::string_view task_id,
                                                  const std::vector<TimelineTreeView>& trees,
                                                  int64_t now_ms);

void reconcileControlEntry(TimelineAnnotationEntry& ann,
                           const std::vector<TimelineTreeView>& trees,
                           int64_t at_ms);

void syncActiveTreeToSessionView(SessionTimelineView& view);

TimelineTaskNode parseTaskJson(const nlohmann::json& j, int64_t fallback_ts);
TimelineAnnotationEntry parseAnnotationJson(const nlohmann::json& aj, int64_t fallback_ts);
nlohmann::json serializeTaskJson(const TimelineTaskNode& n);
nlohmann::json serializeTreeJson(const TimelineTreeView& tr);

// 将 timeline_tasks 的局部 patch 数组应用到目标树，并自动重算指标与修订历史
void applyTaskPatchesToTree(TimelineTreeView& tr, const nlohmann::json& patches, int64_t now_ts);

void recordRevisionsDiff(const std::vector<TimelineTaskNode>& before_tasks,
                         std::vector<TimelineTaskNode>& after_tasks,
                         int64_t at_ms);

// 将单条 plugin:timeline:* / plugin:timeline/* 事件应用到会话时间线视图
void applyTimelineRecord(SessionTimelineView& view,
                         std::string_view etype,
                         const nlohmann::json& data,
                         int64_t ts_ms);

// 检查点导入预处理结果（校验 2 MiB 限制、生成幂等内容哈希 ID、将活跃叶任务暂停并记录待续作清单）
struct PreparedCheckpointImport {
  bool ok = false;
  std::string tree_id;
  std::string title;
  nlohmann::json import_payload;
  std::vector<std::string> resume_task_ids;
  std::string error;
};

PreparedCheckpointImport prepareCheckpointImport(std::string_view session_id,
                                                 std::string_view json_content,
                                                 bool copy_as_new,
                                                 int64_t now_ts);

// 导出单棵任务树为便携 dsh-timeline-tree v1 检查点 JSON（不含控制请求，含 <= 2 MiB 限制）
std::string formatCheckpointExport(const SessionTimelineView& view,
                                   const TimelineTreeView& tree,
                                   int64_t now_ts);

// 构建轮首运行时状态快照文本（对齐原版 guidance.ts timeline:state）
std::string buildTurnStateContextPayload(const SessionTimelineView& view);

}  // namespace dsh::plugin::timeline_detail
