#pragma once

#include "ui/model/chat_models.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <string_view>

namespace dsh::ui {
namespace {

// 传入 description 时必须为非空白字符串；省略则有效，由结果元数据决定是否为一次性终端 Shell
bool bashArgsAllowTerminal(const nlohmann::json& args) {
  if (!args.is_object()) return false;
  const auto it = args.find("description");
  if (it == args.end()) return true;
  if (!it->is_string()) return false;
  const auto& text = it->get_ref<const std::string&>();
  return !std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

// 记录的工作区路径可能来自 Windows 本地或 Linux/macOS 远端，不能依赖宿主平台的 path::is_absolute
bool isAbsoluteRecordedPath(std::string_view raw) {
  if (raw.empty()) return false;
  if (raw.front() == '/' || raw.front() == '\\') return true;
  return raw.size() >= 3 && std::isalpha(static_cast<unsigned char>(raw[0])) != 0 && raw[1] == ':' &&
         (raw[2] == '/' || raw[2] == '\\');
}

// 结果 meta 记录的 bash/pwsh 一次性调用绝对 cwd；持久 Shell 也记录 cwd，
// 因此排除 kind=persistent，避免为持久 Shell 推断一次性退出状态。
bool isSettledOneShotShellMeta(const nlohmann::json& meta) {
  if (!meta.is_object()) return false;
  const auto cwd_it = meta.find("cwd");
  if (cwd_it == meta.end() || !cwd_it->is_string() || cwd_it->get_ref<const std::string&>().empty()) return false;
  if (!isAbsoluteRecordedPath(cwd_it->get_ref<const std::string&>())) return false;
  const auto kind_it = meta.find("kind");
  return kind_it == meta.end() || !kind_it->is_string() || kind_it->get<std::string>() != "persistent";
}

bool isSettledOneShotShell(const ChatDisplayItem& item, const nlohmann::json& meta) {
  return (item.tool_name == L"bash" || item.tool_name == L"pwsh") && isSettledOneShotShellMeta(meta);
}

// 前台 Shell 超时转后台时结果 meta 记录 kind=promoted
bool isPromotedShellMeta(const nlohmann::json& meta) {
  if (!meta.is_object()) return false;
  const auto kind_it = meta.find("kind");
  return kind_it != meta.end() && kind_it->is_string() &&
         kind_it->get_ref<const std::string&>() == "promoted";
}

// 历史会话的超时转后台结果只在输出末行留下标记：
// `[still running after <耗时>ms; moved to background job <jobId>]`
bool hasPromotedShellMarker(std::string_view output) {
  // 标记必须位于输出最末（末尾带换行不算）
  if (const size_t nl = output.rfind('\n'); nl != std::string_view::npos) output.remove_prefix(nl + 1);
  constexpr std::string_view kPrefix = "[still running after ";
  constexpr std::string_view kMiddle = "ms; moved to background job ";
  if (!output.starts_with(kPrefix) || !output.ends_with(']')) return false;
  output.remove_prefix(kPrefix.size());
  output.remove_suffix(1);
  const size_t sep = output.find(kMiddle);
  if (sep == std::string_view::npos || sep == 0) return false;
  if (output.substr(0, sep).find(';') != std::string_view::npos) return false;
  const std::string_view job = output.substr(sep + kMiddle.size());
  return !job.empty() && job.find(']') == std::string_view::npos;
}

}  // namespace
}  // namespace dsh::ui
