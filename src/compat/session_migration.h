#pragma once

#include "base/result.h"
#include "compat/session_types.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <vector>

namespace dsh::compat {

// rc.4 v0→v1→v2→v3→v4 全链迁移的产物：严格校验后的 v4 逻辑会话。
struct MigratedSession {
  SessionHeader header;
  std::vector<SessionEvent> events;
  uint64_t inherited_event_count = 0;
};

// 按原版 rc.4 的相邻迁移链把旧版会话（仅 v0–v3）的物理 header 与物理行转换为 v4。
// 任一阶段发现未知事件、缺少迁移边或损坏数据都整体拒绝并返回错误，绝不产出部分结果；
// 不读写磁盘、不修改输入，由调用方在成功后才发布新的 v4 generation。
// children 是原版 v3→v4 要求的外部历史子会话证据（形状同 rc.4 childCatalogSource：
// {childId, childCreatedAt, descriptorCount, descriptor}），由存储层从同一 sessions 根收集；
// 空数组表示“已确认没有直属子会话”，迁移会在末尾为每条证据补齐缺失的 subagent/catalog。
Result<MigratedSession> migrateSessionToV4(const nlohmann::json& physical_header,
                                           const std::vector<nlohmann::json>& physical_rows,
                                           const std::vector<nlohmann::json>& children = {});

}  // namespace dsh::compat
