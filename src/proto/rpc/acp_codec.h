#pragma once

#include "compat/attachments.h"
#include "compat/session_types.h"
#include "llm/provider.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::proto::rpc {

inline constexpr int kAcpProtocolVersion = 1;

// 将 DSH turn/end 原因精确映射为 ACP v1 标准 StopReason
std::string acpTurnEndToStopReason(const nlohmann::json& turn_end_reason, bool explicitly_cancelled);

// 从已提交的 SessionEvent 构建标准 ACP session/update 增量列表
std::vector<nlohmann::json> buildAcpSessionUpdates(
    const compat::SessionEvent& event,
    const compat::AttachmentStore* attachments,
    std::optional<int> context_window_tokens = std::nullopt,
    std::optional<int64_t> used_context_tokens = std::nullopt);

// 解析客户端入站 ACP prompt 数组为文本与持久化附件引用
void parseAcpPromptBlocks(const nlohmann::json& prompt_array,
                          bool image_enabled,
                          compat::AttachmentStore* attachments,
                          std::string& out_text,
                          std::vector<llm::ContentBlock>& out_extra_blocks);

// 构建与解析 ACP session/list 稳定游标（Base64URL([createdAt, sessionId])）
std::string encodeAcpSessionCursor(int64_t created_at_ms, std::string_view session_id);
std::optional<std::pair<int64_t, std::string>> decodeAcpSessionCursor(std::string_view cursor);

// 构建标准 ACP SessionConfigOption 列表（provider/model 分组选择器 + reasoning_effort）
nlohmann::json buildAcpConfigOptions(const llm::ProviderRegistry& providers,
                                     const llm::ModelSelection& current);

// 解析并校验 ACP model 选择器值（JSON 数组字符串 "[\"provider\",\"model\"]"）
std::optional<std::pair<std::string, std::string>> parseAcpModelValue(std::string_view raw_value);

}  // namespace dsh::proto::rpc
