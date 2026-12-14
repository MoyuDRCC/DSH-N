#pragma once

#include "compat/session_store.h"

#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

// 核心层跨会话引用展开器（Desktop / CLI / SDK / ACP 共享）：
// 提取提示词中的 dsh-session://<session_id> 引用，并在工作区边界内拼装精简 XML 上下文块
std::vector<std::string> extractReferencedSessionIds(std::string_view prompt_text);

std::string buildSessionReferenceContextXml(const compat::SessionStore& store,
                                            std::string_view prompt_text,
                                            std::string_view caller_workspace,
                                            size_t max_chars_per_session = 6000);

}  // namespace dsh::agent
