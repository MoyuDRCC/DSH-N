#pragma once

#include "compat/session_types.h"
#include "llm/types.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace dsh::agent {

// 从 BCP 47 语言标签映射到 8 语种表（未知回退 en）
std::string_view normalizeReminderLanguage(std::string_view locale_or_lang) noexcept;

// 渲染 `<date>,<weekday>,,Web,<language>` 元数据行
std::string renderLatestReminderLine(int64_t now_epoch_ms, std::string_view language_code);

// 构造可持久化的 latest-reminder 用户角色事件（source.kind="latest-reminder", form="snapshot"）
llm::Message buildLatestReminderMessage(int64_t now_epoch_ms, std::string_view language_code);

// 判断单条用户消息是否为真实人类输入（仅当本步包含人类输入时才追加 latest-reminder）
bool isHumanUserMessage(const llm::Message& msg) noexcept;

}  // namespace dsh::agent
