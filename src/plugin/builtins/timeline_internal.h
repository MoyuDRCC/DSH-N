#pragma once

#include "compat/config_store.h"
#include "compat/paths.h"
#include "plugin/builtins/timeline_store.h"
#include "plugin/plugin_context.h"
#include "plugin/services/observability_services.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::plugin::timeline_detail {

// 子智能体禁止调用的 5 个时间线规划工具名称
inline constexpr std::array<std::string_view, 5> kTimelinePlanningTools = {
    "timeline_tree",
    "timeline_tasks",
    "timeline_pull",
    "timeline_read",
    "timeline_reply",
};

inline bool isTimelinePlanningTool(std::string_view name) noexcept {
  for (const auto tool : kTimelinePlanningTools) {
    if (tool == name) return true;
  }
  return false;
}

// 读取当前应用界面语言（中文 "zh-CN" / 英文 "en"，为空默认 "zh-CN"）
inline std::string resolveUiLanguageFromStore(const compat::ConfigStore* store = nullptr) {
  auto normalizeUiLang = [](std::string_view raw) -> std::string {
    std::string s = trimAscii(raw);
    if (s.empty()) return "zh-CN";
    std::string low = s;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (low.starts_with("en")) return "en";
    if (low.starts_with("zh")) return "zh-CN";
    return s;
  };
  auto loaded = store ? store->load() : compat::ConfigStore(compat::resolveDshHome()).load();
  return loaded ? normalizeUiLang(loaded.value().language) : std::string{"zh-CN"};
}

// 解析时间线实际输出语言："chat" 不指定语言（返回空串）；"ui" 跟随应用界面语言；其余返回显式语种
inline std::string resolveTimelineOutputLanguage(std::string_view configured,
                                                 const compat::ConfigStore* store = nullptr) {
  const std::string lang = trimAscii(configured);
  if (lang == "chat") return {};
  if (lang.empty() || lang == "ui") return resolveUiLanguageFromStore(store);
  return lang;
}

// timeline_plugin.cpp 与 timeline_tools.cpp 共享的极简内部服务接口
class TimelineToolService : public TimelineService {
public:
  virtual std::string taskPrompt() const = 0;
  virtual bool isSessionRunning(std::string_view session_id) const = 0;
  virtual void ensureHydratedFromLive(std::string_view session_id) = 0;
  virtual void applyLiveEvent(std::string_view session_id,
                              std::string_view etype,
                              const nlohmann::json& data,
                              int64_t ts_ms = 0,
                              uint64_t event_seq = 0) = 0;
};

// 向插件上下文注册 5 个时间线规划工具（timeline_tree/tasks/pull/read/reply）与 /timeline 斜杠命令
void registerTimelineTools(PluginContext& ctx, const std::shared_ptr<TimelineToolService>& svc);
void registerTimelineSlashCommand(PluginContext& ctx, const std::shared_ptr<TimelineToolService>& svc);

}  // namespace dsh::plugin::timeline_detail
