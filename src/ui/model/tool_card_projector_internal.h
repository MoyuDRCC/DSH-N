#pragma once

#include "ui/model/chat_models.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <string_view>

namespace dsh::ui {
namespace {

// 传入 description 时必须为非空白字符串；省略则有效，由结果元数据决定是否为一次性 Bash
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

// 原版只把记录绝对 cwd 的一次性 Bash 展示为终端；DSH-N 持久 Shell 也记录 cwd，
// 因此再排除 kind=persistent，避免为持久 Shell 推断一次性退出状态。
bool isSettledOneShotBash(const ChatDisplayItem& item, const nlohmann::json& meta) {
  if (item.tool_name != L"bash" || !meta.is_object()) return false;
  const auto cwd_it = meta.find("cwd");
  if (cwd_it == meta.end() || !cwd_it->is_string() || cwd_it->get_ref<const std::string&>().empty()) return false;
  if (!isAbsoluteRecordedPath(cwd_it->get_ref<const std::string&>())) return false;
  const auto kind_it = meta.find("kind");
  return kind_it == meta.end() || !kind_it->is_string() || kind_it->get<std::string>() != "persistent";
}

}  // namespace
}  // namespace dsh::ui
