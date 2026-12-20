#include "agent/system_prompt.h"

#include "agent/surface.h"
#include "llm/provider.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace dsh::agent {

namespace {

// 定位当前压缩纪元的起始索引：仅取最近一次成功 compaction/summary 之后的事件序列
size_t findCurrentEpochStart(const std::vector<compat::SessionEvent>& events) noexcept {
  for (size_t i = events.size(); i > 0; --i) {
    if (events[i - 1].type == "compaction/summary") {
      return i;
    }
  }
  return 0;
}

// 收集当前活跃表面上 developer/message 中工具增删指令引用的工具名（防止 tool_reference 悬空）
std::unordered_set<std::string> collectSurfaceReferencedTools(
    const std::vector<compat::SessionEvent>& events) {
  std::unordered_set<std::string> refs;
  for (const auto& n : buildSurfaceNodes(events)) {
    if (n.event_type != "developer/message") continue;
    for (const auto& blk : n.message.content) {
      if ((blk.type == llm::ContentBlock::Type::ToolAddition ||
           blk.type == llm::ContentBlock::Type::ToolRemoval) &&
          !blk.tool_name.empty()) {
        refs.insert(blk.tool_name);
      }
    }
  }
  return refs;
}

llm::ToolSchema parseHeaderToolSchema(const nlohmann::json& tj, bool defer_loading) {
  return llm::ToolSchema{
      tj.value("name", std::string{}),
      tj.value("description", std::string{}),
      tj.value("parameters", nlohmann::json::object()),
      defer_loading,
  };
}

}  // namespace

ToolUpdateMode resolveToolUpdateMode(std::string_view protocol,
                                     const compat::ModelDefinition* mdef,
                                     const llm::ModelSelection& sel) noexcept {
  if (protocol != "deepseek-messages") {
    return ToolUpdateMode::LeadingOnly;
  }
  std::string_view mode;
  if (mdef != nullptr && !mdef->tool_update.empty()) {
    mode = mdef->tool_update;
  } else if (sel.model == "deepseek-flash") {
    mode = "addition-only";
  }
  if (mode == "in-history") return ToolUpdateMode::InHistory;
  if (mode == "addition-only") return ToolUpdateMode::AdditionOnly;
  return ToolUpdateMode::LeadingOnly;
}

ToolUpdateMode resolveToolUpdateMode(const llm::ILlmProvider* provider,
                                     const compat::ModelDefinition* mdef,
                                     const llm::ModelSelection& sel) noexcept {
  if (provider == nullptr) return ToolUpdateMode::LeadingOnly;
  return resolveToolUpdateMode(provider->info().protocol, mdef, sel);
}

RequestHeaderTracker::RequestHeaderTracker(const std::vector<compat::SessionEvent>& existing_events) {
  for (const auto& ev : existing_events) {
    if (!ev.data.is_object()) continue;
    if (ev.type == "request/header" && ev.data.contains("header") && ev.data["header"].is_object()) {
      has_any_header_ = true;
      last_header_json_ = ev.data["header"];
      last_header_tools_.clear();
      last_header_tools_ordered_.clear();
      if (last_header_json_.contains("config") && last_header_json_["config"].is_object()) {
        const auto& cfg = last_header_json_["config"];
        llm::ModelSelection prev_sel;
        prev_sel.provider = cfg.value("provider", std::string{});
        prev_sel.model = cfg.value("model", std::string{});
        prev_sel.reasoning_effort = cfg.value("reasoningEffort", std::string{"off"});
        prev_sel.max_tokens = cfg.value("maxTokens", 8192);
        if (cfg.contains("temperature") && cfg["temperature"].is_number()) {
          prev_sel.temperature = cfg["temperature"].get<double>();
        }
        if (!prev_sel.provider.empty() && !prev_sel.model.empty()) {
          last_header_selection_ = std::move(prev_sel);
        }
      }
      if (last_header_json_.contains("tools") && last_header_json_["tools"].is_array()) {
        for (const auto& tj : last_header_json_["tools"]) {
          if (!tj.is_object()) continue;
          const std::string tname = tj.value("name", std::string{});
          if (!tname.empty()) {
            llm::ToolSchema ts = parseHeaderToolSchema(tj, false);
            last_header_tools_[tname] = ts;
            last_header_tools_ordered_.push_back(std::move(ts));
          }
        }
      }
    } else if (ev.type == "request/context") {
      prev_route_key_ = ev.data.value("provider", std::string{}) + "/" + ev.data.value("model", std::string{});
      last_context_window_ = ev.data.value("contextWindow", int64_t{0});
    }
  }
}

uint64_t RequestHeaderTracker::computeSurfaceGeneration(const std::vector<compat::SessionEvent>& events) {
  std::vector<compat::SessionSeq> live;
  uint64_t generation = 0;
  for (const auto& ev : events) {
    // image/offload 是投影型内容变更：命中活跃 Surface 节点即推进一代
    if (ev.type == "image/offload" && ev.data.is_object() && ev.data.contains("targets") &&
        ev.data["targets"].is_array()) {
      for (const auto& tgt : ev.data["targets"]) {
        if (!tgt.is_object() || !tgt.contains("seq") ||
            (!tgt["seq"].is_number_unsigned() && !tgt["seq"].is_number_integer())) {
          continue;
        }
        if (std::find(live.begin(), live.end(), tgt["seq"].get<compat::SessionSeq>()) != live.end()) {
          ++generation;
          break;
        }
      }
      continue;
    }
    if (!compat::isSurfaceEventType(ev.type)) continue;
    if (const auto* keep = std::get_if<bool>(&ev.surface_op)) {
      if (*keep) live.push_back(ev.seq);
      continue;
    }
    const auto* rep = std::get_if<compat::SurfaceReplace>(&ev.surface_op);
    if (rep == nullptr) continue;
    auto first = std::find(live.begin(), live.end(), rep->start_seq);
    auto last = (first == live.end()) ? live.end() : std::find(first, live.end(), rep->end_seq);
    if (first == live.end() || last == live.end()) continue;
    // 有效区间替换：旧节点被遮蔽并写入新节点，推进一代内容代次
    auto pos = live.erase(first, std::next(last));
    live.insert(pos, ev.seq);
    ++generation;
  }
  return generation;
}

std::vector<compat::SessionEvent> RequestHeaderTracker::reconcile(
    const llm::ModelSelection& sel,
    const std::vector<llm::ToolSchema>& tool_schemas,
    int64_t context_window,
    bool& resumed_header_pending,
    bool& request_header_logged,
    uint64_t& request_surface_generation,
    uint64_t current_surface_generation,
    compat::SessionSeq next_seq,
    int turn,
    int step,
    int64_t now_ms) {
  std::vector<compat::SessionEvent> out;
  nlohmann::json cfg_json = {{"provider", sel.provider}, {"model", sel.model}};
  if (!sel.reasoning_effort.empty() && sel.reasoning_effort != "off") cfg_json["reasoningEffort"] = sel.reasoning_effort;
  if (sel.max_tokens > 0) cfg_json["maxTokens"] = sel.max_tokens;
  if (sel.temperature.has_value()) cfg_json["temperature"] = *sel.temperature;

  nlohmann::json hdr_json = {{"config", std::move(cfg_json)}};
  std::map<std::string, llm::ToolSchema> cur_tools;
  if (!tool_schemas.empty()) {
    nlohmann::json t_arr = nlohmann::json::array();
    for (const auto& ts : tool_schemas) {
      t_arr.push_back({{"name", ts.name}, {"description", ts.description}, {"parameters", ts.input_schema}});
      cur_tools[ts.name] = ts;
    }
    hdr_json["tools"] = std::move(t_arr);
  }

  const bool header_changed = (!has_any_header_ || hdr_json != last_header_json_);
  // 对齐原版 buildRequest：表面内容代次变化（压缩/替换/投影）或显式声明时开始新的消息 series
  bool starts_series = (current_surface_generation != request_surface_generation);
  if (request_header_logged && resumed_header_pending) starts_series = true;
  std::string reason;
  if (!request_header_logged) {
    // 循环实例的首个请求：空日志为 initial，已有历史为 resume（重载/分叉种子）
    reason = has_any_header_ ? "resume" : "initial";
  } else if (header_changed) {
    reason = "change";
  } else if (starts_series) {
    reason = "series";
  }

  if (!reason.empty()) {
    const bool had_prev_header = has_any_header_;
    resumed_header_pending = false;
    has_any_header_ = true;
    request_header_logged = true;

    nlohmann::json header_data = {{"reason", reason}, {"header", hdr_json}};
    // reason=series 本身即新系列；其余原因仅在同时开启新 series 时附带 startsSeries:true
    if (reason != "series" && starts_series) header_data["startsSeries"] = true;
    const compat::SessionSeq header_seq = next_seq++;
    out.push_back({"request/header", 0, now_ms, std::move(header_data)});

    if (reason != "series" && had_prev_header && header_changed) {
      llm::Message dev_msg;
      dev_msg.role = llm::Message::Role::Developer;
      dev_msg.source = {{"kind", "tool-registry"}};
      bool has_additions = false;
      for (const auto& [old_name, _] : last_header_tools_) {
        if (!cur_tools.contains(old_name)) {
          llm::ContentBlock b;
          b.type = llm::ContentBlock::Type::ToolRemoval;
          b.tool_name = old_name;
          dev_msg.content.push_back(std::move(b));
        }
      }
      for (const auto& [new_name, _] : cur_tools) {
        if (!last_header_tools_.contains(new_name)) {
          has_additions = true;
          llm::ContentBlock b;
          b.type = llm::ContentBlock::Type::ToolAddition;
          b.tool_name = new_name;
          dev_msg.content.push_back(std::move(b));
        }
      }
      if (!dev_msg.content.empty()) {
        compat::SessionEvent dev_ev{"developer/message", 0, now_ms,
                                    {{"turn", turn}, {"step", step}, {"message", llm::messageToJson(dev_msg)}}};
        dev_ev.surface_op = true;
        if (has_additions) dev_ev.data["headerSeq"] = header_seq;
        out.push_back(std::move(dev_ev));
        ++next_seq;
      }
    }
    last_header_json_ = std::move(hdr_json);
    last_header_tools_ = std::move(cur_tools);
    last_header_tools_ordered_ = tool_schemas;
    last_header_selection_ = sel;
  }
  resumed_header_pending = false;
  request_surface_generation = current_surface_generation;

  const std::string route_key = sel.provider + "/" + sel.model;
  if (route_key != prev_route_key_ || (context_window > 0 && context_window != last_context_window_)) {
    prev_route_key_ = route_key;
    last_context_window_ = context_window;
    nlohmann::json rc = {{"provider", sel.provider}, {"model", sel.model}};
    // 对齐原版 usage-projection：contextWindow 为正整数可选字段，未知（<=0）时必须省略
    if (context_window > 0) rc["contextWindow"] = context_window;
    out.push_back({"request/context", 0, now_ms, std::move(rc)});
  }
  return out;
}

std::vector<llm::ToolSchema> RequestHeaderTracker::projectWireTools(
    const std::vector<compat::SessionEvent>& events,
    const std::vector<llm::ToolSchema>& current_tools,
    ToolUpdateMode mode) const {
  // LeadingOnly：不支持对话中途动态工具变更，每步直接发送当前生效工具集且不设 defer_loading
  if (mode == ToolUpdateMode::LeadingOnly) {
    std::vector<llm::ToolSchema> immediate = current_tools;
    for (auto& ts : immediate) ts.defer_loading = false;
    return immediate;
  }

  const size_t epoch_start = findCurrentEpochStart(events);
  std::vector<llm::ToolSchema> history_tools;
  std::unordered_set<std::string> seen;
  std::unordered_set<std::string> baseline_names;
  bool found_baseline = false;

  for (size_t i = epoch_start; i < events.size(); ++i) {
    const auto& ev = events[i];
    if (ev.type != "request/header" || !ev.data.is_object() ||
        !ev.data.contains("header") || !ev.data["header"].is_object()) {
      continue;
    }
    const auto& hdr = ev.data["header"];
    if (!hdr.contains("tools") || !hdr["tools"].is_array()) continue;
    // 对齐原版 tool-history：series 边界（reason=series 或 startsSeries）重置基线，之前的工具不再延续 defer_loading 归属
    const bool reason_series = ev.data.contains("reason") && ev.data["reason"].is_string() &&
                               ev.data["reason"].get_ref<const std::string&>() == "series";
    const bool starts_series = reason_series ||
                              (ev.data.contains("startsSeries") && ev.data["startsSeries"].is_boolean() &&
                               ev.data["startsSeries"].get<bool>());
    if (starts_series) {
      found_baseline = false;
      seen.clear();
      baseline_names.clear();
      history_tools.clear();
    }

    if (!found_baseline) {
      found_baseline = true;
      for (const auto& tj : hdr["tools"]) {
        if (!tj.is_object()) continue;
        const std::string tname = tj.value("name", std::string{});
        if (tname.empty() || !seen.insert(tname).second) continue;
        baseline_names.insert(tname);
        history_tools.push_back(parseHeaderToolSchema(tj, false));
      }
    } else {
      for (const auto& tj : hdr["tools"]) {
        if (!tj.is_object()) continue;
        const std::string tname = tj.value("name", std::string{});
        if (tname.empty() || !seen.insert(tname).second) continue;
        history_tools.push_back(parseHeaderToolSchema(tj, true));
      }
    }
  }

  if (!found_baseline) {
    std::vector<llm::ToolSchema> immediate = current_tools;
    for (auto& ts : immediate) ts.defer_loading = false;
    return immediate;
  }

  // AdditionOnly：严格保留历史不可变基线前缀，后续动态新增工具以 defer_loading=true 稳定追加
  if (mode == ToolUpdateMode::AdditionOnly) {
    for (const auto& ts : current_tools) {
      if (ts.name.empty() || !seen.insert(ts.name).second) continue;
      llm::ToolSchema deferred = ts;
      deferred.defer_loading = true;
      history_tools.push_back(std::move(deferred));
    }
    return history_tools;
  }

  // InHistory：优先按当前存活集合投影（同时保留活跃 developer/message 引用的历史工具以维持 tool_reference 合法性），
  // 处于基线内的工具保持 defer_loading=false，中途动态新增工具标注 defer_loading=true
  std::unordered_map<std::string, const llm::ToolSchema*> live_map;
  live_map.reserve(current_tools.size());
  for (const auto& ts : current_tools) {
    if (!ts.name.empty()) live_map[ts.name] = &ts;
  }
  const auto surface_refs = collectSurfaceReferencedTools(events);

  std::vector<llm::ToolSchema> wire_tools;
  wire_tools.reserve(history_tools.size() + current_tools.size());
  std::unordered_set<std::string> emitted;
  for (const auto& ht : history_tools) {
    const bool is_live = live_map.contains(ht.name);
    if (!is_live && !surface_refs.contains(ht.name)) continue;
    if (!emitted.insert(ht.name).second) continue;
    llm::ToolSchema projected = is_live ? *live_map[ht.name] : ht;
    projected.defer_loading = !baseline_names.contains(ht.name);
    wire_tools.push_back(std::move(projected));
  }
  for (const auto& ts : current_tools) {
    if (ts.name.empty() || !emitted.insert(ts.name).second) continue;
    llm::ToolSchema deferred = ts;
    deferred.defer_loading = !baseline_names.contains(ts.name);
    wire_tools.push_back(std::move(deferred));
  }
  return wire_tools;
}

}  // namespace dsh::agent
