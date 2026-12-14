#pragma once

#include "compat/session_types.h"
#include "llm/types.h"

#include <cstddef>
#include <optional>
#include <vector>

namespace dsh::agent {

// 默认每隔 64 条已完成助手消息且未更新 todo 时触发一次有界提醒
inline constexpr int kDefaultTodoReminderIntervalSteps = 64;
// 单次完整提醒的最大字符预算（16 KiB）
inline constexpr size_t kDefaultTodoReminderMaxChars = 16u * 1024u;

// 基于历史事件流检查当前会话是否满足 todo-reminder 注入条件：
// 1. 当前激活工具集中包含 todo_write
// 2. 最新 todo/write 存在未完成（非 completed）项
// 3. 自上次 todo/write 或上次 todo-reminder 以来的已完成 assistant/message 达到 interval_steps
// 满足时返回带 source.kind="todo-reminder" 且有界截断的 <system-reminder> 用户消息，否则返回 nullopt。
std::optional<llm::Message> buildTodoReminderIfDue(
    const std::vector<compat::SessionEvent>& events,
    const std::vector<llm::ToolSchema>& active_tools,
    int interval_steps = kDefaultTodoReminderIntervalSteps,
    size_t max_chars = kDefaultTodoReminderMaxChars);

}  // namespace dsh::agent
