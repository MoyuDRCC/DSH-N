#include "agent/ptc_executor.h"

#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace dsh::agent {

namespace {

bool isBareTsIdentifier(std::string_view name) {
  if (name.empty()) return false;
  auto isStart = [](unsigned char c) { return std::isalpha(c) || c == '_' || c == '$'; };
  auto isPart = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '$'; };
  if (!isStart(static_cast<unsigned char>(name.front()))) return false;
  for (size_t i = 1; i < name.size(); ++i) {
    if (!isPart(static_cast<unsigned char>(name[i]))) return false;
  }
  return true;
}

std::string renderTsKey(std::string_view name) {
  return isBareTsIdentifier(name) ? std::string(name) : nlohmann::json(name).dump();
}

std::string tsIndent(int level) {
  return std::string(static_cast<size_t>(std::max(0, level)) * 2u, ' ');
}

std::string formatJsDocLine(std::string_view desc, int indent) {
  if (desc.empty()) return {};
  std::string collapsed;
  collapsed.reserve(desc.size());
  bool prev_space = true;
  for (unsigned char c : desc) {
    if (std::isspace(c)) {
      if (!prev_space) {
        collapsed.push_back(' ');
        prev_space = true;
      }
    } else {
      collapsed.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
  if (collapsed.empty()) return {};

  // 转义 JSDoc 闭合标记，防止工具描述破坏生成的 .d.ts 注释块
  std::string safe;
  safe.reserve(collapsed.size());
  for (size_t i = 0; i < collapsed.size(); ++i) {
    if (collapsed[i] == '*' && i + 1 < collapsed.size() && collapsed[i + 1] == '/') {
      safe.append("*\\/");
      ++i;
    } else {
      safe.push_back(collapsed[i]);
    }
  }
  return tsIndent(indent) + "/** " + safe + " */\n";
}

// 将 JSON Schema 确定性地投影为 TypeScript 类型字面量
std::string jsonSchemaToTs(const nlohmann::json& node, int indent = 0, int depth = 0) {
  if (depth > 16 || !node.is_object() || node.empty()) return "JsonValue";

  const char* union_key = (node.contains("oneOf") && node["oneOf"].is_array() && !node["oneOf"].empty())
                              ? "oneOf"
                              : ((node.contains("anyOf") && node["anyOf"].is_array() && !node["anyOf"].empty())
                                     ? "anyOf"
                                     : nullptr);
  if (union_key != nullptr) {
    std::string out;
    for (size_t i = 0; i < node[union_key].size(); ++i) {
      if (i > 0) out += " | ";
      out += jsonSchemaToTs(node[union_key][i], indent, depth + 1);
    }
    return out;
  }
  if (node.contains("const")) {
    return node["const"].dump();
  }
  if (node.contains("enum") && node["enum"].is_array() && !node["enum"].empty()) {
    std::string out;
    for (size_t i = 0; i < node["enum"].size(); ++i) {
      if (i > 0) out += " | ";
      out += node["enum"][i].dump();
    }
    return out;
  }

  // 支持 JSON Schema 数组型联合类型（如 MCP 常见的 "type": ["string", "null"]）
  if (node.contains("type") && node["type"].is_array() && !node["type"].empty()) {
    std::vector<std::string> parts;
    for (const auto& elem : node["type"]) {
      if (!elem.is_string()) continue;
      nlohmann::json single = node;
      single["type"] = elem;
      std::string ts = jsonSchemaToTs(single, indent, depth + 1);
      if (std::find(parts.begin(), parts.end(), ts) == parts.end()) {
        parts.push_back(std::move(ts));
      }
    }
    if (!parts.empty()) {
      std::string joined;
      for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) joined += " | ";
        joined += parts[i];
      }
      return joined;
    }
  }

  const std::string t = (node.contains("type") && node["type"].is_string())
                            ? node["type"].get<std::string>()
                            : std::string{};
  if (t == "string") return "string";
  if (t == "number" || t == "integer") return "number";
  if (t == "boolean") return "boolean";
  if (t == "null") return "null";

  if (t == "array") {
    if (!node.contains("items") || !node["items"].is_object()) return "JsonValue[]";
    const std::string elem = jsonSchemaToTs(node["items"], indent, depth + 1);
    const bool needs_paren = (elem.find('|') != std::string::npos || elem.find('&') != std::string::npos);
    return needs_paren ? ("(" + elem + ")[]") : (elem + "[]");
  }

  if (t == "object" || node.contains("properties")) {
    const bool open = !(node.contains("additionalProperties") && node["additionalProperties"].is_boolean() &&
                        !node["additionalProperties"].get<bool>());
    if (!node.contains("properties") || !node["properties"].is_object() || node["properties"].empty()) {
      return open ? "Record<string, JsonValue>" : "Record<string, never>";
    }

    std::unordered_set<std::string> req_set;
    if (node.contains("required") && node["required"].is_array()) {
      for (const auto& r : node["required"]) {
        if (r.is_string()) req_set.insert(r.get<std::string>());
      }
    }

    const auto& props = node["properties"];
    std::vector<std::string> keys;
    keys.reserve(props.size());
    for (auto it = props.begin(); it != props.end(); ++it) keys.push_back(it.key());
    std::sort(keys.begin(), keys.end());

    std::ostringstream ss;
    ss << "{\n";
    for (const auto& k : keys) {
      const auto& p = props[k];
      if (p.is_object() && p.contains("description") && p["description"].is_string()) {
        ss << formatJsDocLine(p["description"].get_ref<const std::string&>(), indent + 1);
      }
      ss << tsIndent(indent + 1) << renderTsKey(k) << (req_set.contains(k) ? "" : "?") << ": "
         << jsonSchemaToTs(p, indent + 1, depth + 1) << ";\n";
    }
    ss << tsIndent(indent) << "}";
    if (open) ss << " & Record<string, JsonValue>";
    return ss.str();
  }

  return "JsonValue";
}

// 从规范 MCP 工具名 mcp__<server>__<tool> 提取服务器标识（取末段 __ 分隔，兼容含 __ 的服务器名）
std::string_view extractMcpServerName(std::string_view tool_name) noexcept {
  constexpr std::string_view kPrefix = "mcp__";
  if (!tool_name.starts_with(kPrefix)) return {};
  const size_t sep = tool_name.rfind("__");
  if (sep == std::string_view::npos || sep <= kPrefix.size() || sep + 2 >= tool_name.size()) {
    return {};
  }
  return tool_name.substr(kPrefix.size(), sep - kPrefix.size());
}

// 判断工具是否为本会话通过 load_tools 按需加载的 MCP 工具（load_tools 自身留在主 tools:sdk）
bool isLoadedOnDemandMcpTool(std::string_view tool_name,
                             const ToolActivationContext& act_ctx) noexcept {
  if (!tool_name.starts_with("mcp__") || tool_name.ends_with("__load_tools")) return false;
  if (extractMcpServerName(tool_name).empty()) return false;
  return act_ctx.loaded_mcp_tools.contains(std::string(tool_name));
}

// 收敛空白并转义 markdown 标题/代码围栏风险字符，保证每个工具的说明段落稳定可读
std::string collapseSdkProse(std::string_view desc) {
  std::string out;
  out.reserve(desc.size());
  bool prev_space = true;
  for (unsigned char c : desc) {
    if (std::isspace(c)) {
      if (!prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  if (!out.empty() && (out.front() == '#' || out.starts_with("```"))) out.insert(out.begin(), '\\');
  return out;
}

// 嵌套工具 schema 移除提权字段（canonical sandbox_permissions / justification）；
// 其它无关字段原样保留。PTC 受限运行时下提权只在外层 run_code 进行一次。
nlohmann::json omitEscalationParameters(nlohmann::json params) {
  if (!params.is_object() || !params.contains("properties") || !params["properties"].is_object()) {
    return params;
  }
  auto& props = params["properties"];
  bool removed = false;
  if (props.contains("sandbox_permissions")) {
    props.erase("sandbox_permissions");
    removed = true;
  }
  if (props.contains("justification")) {
    props.erase("justification");
    removed = true;
  }
  if (!removed) return params;
  if (params.contains("required") && params["required"].is_array()) {
    auto& req = params["required"];
    for (auto it = req.begin(); it != req.end();) {
      if (it->is_string() &&
          (it->get<std::string>() == "sandbox_permissions" || it->get<std::string>() == "justification")) {
        it = req.erase(it);
      } else {
        ++it;
      }
    }
    if (req.empty()) params.erase("required");
  }
  return params;
}

// 每个工具渲染为独立的 markdown 小节：固定标题 + 折叠说明 + tools.<name> 签名代码块；
// 工具说明/签名按名字字典序输出，保证同一工具集字节稳定。
std::string renderToolSdkSection(const ToolRegistry& tools, const llm::ToolSchema& sc) {
  auto tool_ptr = tools.find(sc.name);
  nlohmann::json params = omitEscalationParameters(sc.input_schema.is_object() ? sc.input_schema : nlohmann::json::object());
  const std::string args_ts = jsonSchemaToTs(params, 0);
  std::string out_type = "JsonValue";
  if (sc.name == "read_image") {
    out_type = "Image";
  } else if (tool_ptr) {
    const nlohmann::json out_sc = tool_ptr->outputSchema();
    if (out_sc.is_object() && !out_sc.empty()) out_type = jsonSchemaToTs(out_sc, 0);
  }
  const std::string binding = "tools." + renderTsKey(sc.name);
  const std::string heading = "Available `run_code` tool `" + sc.name + "`:";
  const std::string desc = collapseSdkProse(sc.description);
  std::string out = heading + "\n\n";
  if (!desc.empty()) out += desc + "\n";
  out += "```ts\n" + binding + ": (args: " + args_ts + ") => Promise<" + out_type + ">\n```";
  if (tool_ptr) {
    std::string fdts = tool_ptr->ptcFacadeDts();
    if (!fdts.empty()) out += "\n\n" + fdts;
  }
  return out;
}

std::string renderToolSdkSections(const ToolRegistry& tools, const std::vector<llm::ToolSchema>& schemas) {
  std::string out;
  for (const auto& sc : schemas) {
    const std::string section = renderToolSdkSection(tools, sc);
    if (!out.empty()) out += "\n\n";
    out += section;
  }
  return out;
}

// 判断子调用是否属于阻塞等待用户响应的人工交互工具（等待期间需暂停 PTC 看门狗计时）
bool isHumanInteractionTool(std::string_view tool_name) noexcept {
  return tool_name == "ask_user_question" || tool_name == "exit_plan_mode";
}

// 可暂停的 PTC 超时看门狗控制器：
// 在 ask_user_question / exit_plan_mode 阻塞等待人工响应期间冻结预算时钟并撤回看门狗，
// 等待结束后顺延截止时间并重新挂载，避免用户审阅长方案超过 120s 被强杀。
class PtcWatchdogController final : public std::enable_shared_from_this<PtcWatchdogController> {
public:
  PtcWatchdogController(std::shared_ptr<std::stop_source> stop_src,
                        std::chrono::steady_clock::time_point deadline)
      : stop_src_(std::move(stop_src)), deadline_(deadline) {}

  void start() {
    std::scoped_lock lk(mu_);
    if (stopped_ || timed_out_.load(std::memory_order_acquire)) return;
    armLocked();
  }

  bool pauseForInteraction() {
    uint64_t old_ticket = 0;
    {
      std::scoped_lock lk(mu_);
      if (stopped_ || timed_out_.load(std::memory_order_acquire)) return false;
      const int prev = interaction_wait_active_.fetch_add(1, std::memory_order_acq_rel);
      if (prev == 0) {
        pause_start_ = std::chrono::steady_clock::now();
        old_ticket = ticket_;
        ticket_ = 0;
      }
    }
    if (old_ticket != 0) {
      sharedToolDeadlineWatchdog().disarm(old_ticket);
    }
    return true;
  }

  void resumeAfterInteraction() {
    std::scoped_lock lk(mu_);
    if (interaction_wait_active_.load(std::memory_order_acquire) <= 0) return;
    if (interaction_wait_active_.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    const auto now = std::chrono::steady_clock::now();
    if (now > pause_start_) {
      deadline_ += (now - pause_start_);
    }
    if (!stopped_ && !timed_out_.load(std::memory_order_acquire)) {
      armLocked();
    }
  }

  void stop() {
    uint64_t old_ticket = 0;
    {
      std::scoped_lock lk(mu_);
      stopped_ = true;
      old_ticket = ticket_;
      ticket_ = 0;
    }
    if (stop_src_) stop_src_->request_stop();
    if (old_ticket != 0) {
      sharedToolDeadlineWatchdog().disarm(old_ticket);
    }
  }

  bool isTimedOut() const {
    if (timed_out_.load(std::memory_order_acquire)) return true;
    if (interaction_wait_active_.load(std::memory_order_acquire) > 0) return false;
    std::scoped_lock lk(mu_);
    return !stopped_ && std::chrono::steady_clock::now() > deadline_;
  }

  std::chrono::steady_clock::time_point currentDeadline() const {
    std::scoped_lock lk(mu_);
    return deadline_;
  }

private:
  void armLocked() {
    const auto expected_deadline = deadline_;
    std::weak_ptr<PtcWatchdogController> weak_self = weak_from_this();
    ticket_ = sharedToolDeadlineWatchdog().arm(expected_deadline, [weak_self]() {
      auto self = weak_self.lock();
      if (!self) return;
      std::shared_ptr<std::stop_source> to_stop;
      {
        std::scoped_lock lk(self->mu_);
        // 人工交互等待中、已停止或截止时间已被延后时忽略旧触发
        if (self->stopped_ || self->interaction_wait_active_.load(std::memory_order_acquire) > 0) return;
        if (std::chrono::steady_clock::now() < self->deadline_) return;
        self->timed_out_.store(true, std::memory_order_release);
        self->ticket_ = 0;
        to_stop = self->stop_src_;
      }
      if (to_stop) to_stop->request_stop();
    });
  }

  std::shared_ptr<std::stop_source> stop_src_;
  std::atomic<bool> timed_out_{false};
  std::atomic<int> interaction_wait_active_{0};
  mutable std::mutex mu_;
  std::chrono::steady_clock::time_point deadline_;
  std::chrono::steady_clock::time_point pause_start_;
  uint64_t ticket_ = 0;
  bool stopped_ = false;
};

// 交互门禁代理：仅在工具内部真正阻塞等待用户回答 askQuestions（如 CUA 应用/系统键鼠审批卡）期间精确暂停 PTC 看门狗，
// 避免放宽整个工具的看门狗防护，同时防止用户阅读审批卡片超过脚本默认超时被强杀。
class WatchdogPausingInteractionGate final : public IUserInteractionGate {
public:
  WatchdogPausingInteractionGate(IUserInteractionGate* inner,
                                 std::shared_ptr<PtcWatchdogController> watchdog)
      : inner_(inner), watchdog_(std::move(watchdog)) {}

  UserQuestionResponse askQuestions(std::string_view session_id,
                                    std::string_view call_id,
                                    const std::vector<UserQuestionItem>& questions,
                                    std::stop_token stop) override {
    struct PauseScope {
      std::shared_ptr<PtcWatchdogController> ctrl;
      bool paused = false;
      explicit PauseScope(std::shared_ptr<PtcWatchdogController> c) : ctrl(std::move(c)) {
        if (ctrl) paused = ctrl->pauseForInteraction();
      }
      ~PauseScope() {
        if (paused && ctrl) ctrl->resumeAfterInteraction();
      }
    } scope(watchdog_);
    return inner_->askQuestions(session_id, call_id, questions, stop);
  }

private:
  IUserInteractionGate* inner_;
  std::shared_ptr<PtcWatchdogController> watchdog_;
};

// 宿主桥接实现：管控单次 run_code 内的子调用总额度、图像句柄封装、延迟消息汇总与并发波次调度
class PtcCallBridge final : public IPtcHostBridge {
public:
  PtcCallBridge(std::string root_call_id,
                const BatchExecutionEnv& env,
                std::stop_token turn_stop,
                std::stop_token run_stop,
                std::shared_ptr<PtcWatchdogController> watchdog,
                int64_t timeout_ms,
                int64_t max_sub_calls,
                size_t max_parallel,
                size_t max_output_bytes,
                std::string caller_label)
      : root_call_id_(std::move(root_call_id)),
        env_(env),
        turn_stop_(turn_stop),
        run_stop_(run_stop),
        watchdog_(std::move(watchdog)),
        timeout_ms_(timeout_ms),
        max_sub_calls_(max_sub_calls),
        max_parallel_(max_parallel),
        max_output_bytes_(max_output_bytes),
        caller_label_(std::move(caller_label)),
        session_loaded_mcp_tools_(env.loaded_mcp_tools) {}

  PtcSubCallOutcome invokeOne(const PtcSubCallSpec& spec) override {
    auto batch = invokeBatchInternal({spec});
    return batch.empty() ? PtcSubCallOutcome{false, spec.tool_name, "Empty subcall batch", nullptr, std::nullopt}
                         : std::move(batch[0]);
  }

  std::vector<PtcSubCallOutcome> invokeParallel(const std::vector<PtcSubCallSpec>& specs) override {
    return invokeBatchInternal(specs);
  }

  void recordInspectText(std::string_view text) override {
    std::scoped_lock lk(out_mu_);
    appendBoundedLocked(inspect_buf_, text, true);
  }

  void recordInspectImage(std::string_view hash, std::string_view media_type) override {
    if (hash.empty()) return;
    const std::string canonical_id = compat::canonicalAttachmentId(hash);
    std::scoped_lock lk(out_mu_);
    const bool dup = std::any_of(inspected_images_.begin(), inspected_images_.end(),
                                 [&](const llm::ContentBlock& b) {
                                   return compat::canonicalAttachmentId(b.image_hash) == canonical_id;
                                 });
    if (!dup) {
      llm::ContentBlock b;
      b.type = llm::ContentBlock::Type::Image;
      b.image_hash = canonical_id;
      b.image_media_type = media_type.empty() ? "image/png" : std::string(media_type);
      // 从附件库回探真实尺寸与字节数，保证落盘图像元数据与真实文件一致
      if (env_.attachments) {
        if (auto raw = env_.attachments->getBytes(canonical_id); raw && !raw.value().empty()) {
          b.file_bytes = static_cast<int64_t>(raw.value().size());
          if (auto meta = compat::inspectImageBytes(raw.value())) {
            b.image_media_type = meta->media_type;
            b.image_width = meta->width;
            b.image_height = meta->height;
          }
        }
      }
      inspected_images_.push_back(std::move(b));
    }
  }

  void recordPrintOutput(std::string_view text) override {
    std::scoped_lock lk(out_mu_);
    appendBoundedLocked(print_buf_, text, false);
  }

  std::string abortReason() const override {
    if (turn_stop_.stop_requested()) return "ABORTED: tool call aborted";
    if (watchdog_ && watchdog_->isTimedOut()) {
      return "CODE_RUN_TIMEOUT: run_code exceeded its execution timeout (" +
             std::to_string(timeout_ms_) + " ms)";
    }
    std::scoped_lock lk(abort_mu_);
    if (!quota_abort_msg_.empty()) return quota_abort_msg_;
    if (run_stop_.stop_requested()) return "ABORTED: tool call aborted";
    return {};
  }

  int64_t maxSubCalls() const noexcept override { return max_sub_calls_; }
  int64_t subCallCount() const noexcept { return dispatched_count_.load(std::memory_order_relaxed); }
  bool quotaExceeded() const {
    std::scoped_lock lk(abort_mu_);
    return !quota_abort_msg_.empty();
  }
  bool outputTruncated() const noexcept { return output_truncated_; }
  bool concludeTurn() const noexcept { return conclude_turn_; }

  std::string buildCombinedOutput() const {
    std::scoped_lock lk(out_mu_);
    if (!inspect_buf_.empty() && !print_buf_.empty()) {
      return print_buf_ + (print_buf_.back() == '\n' ? "" : "\n") + inspect_buf_;
    }
    return !inspect_buf_.empty() ? inspect_buf_ : print_buf_;
  }

  std::vector<llm::ContentBlock> takeImages() {
    std::scoped_lock lk(out_mu_);
    return std::move(inspected_images_);
  }

  std::vector<llm::Message> takeDeferredMessages() {
    std::scoped_lock lk(out_mu_);
    return std::move(deferred_messages_);
  }

  std::optional<nlohmann::json> takePromotedPlanReview() {
    std::scoped_lock lk(out_mu_);
    return std::move(promoted_plan_review_);
  }

  std::optional<bool> takeNextPlanMode() {
    std::scoped_lock lk(out_mu_);
    return next_plan_mode_;
  }

  std::vector<std::string> takeNewlyLoadedMcpTools() {
    std::scoped_lock lk(out_mu_);
    return std::move(newly_loaded_mcp_tools_);
  }

private:
  void appendBoundedLocked(std::string& dst, std::string_view chunk, bool add_newline) {
    if (chunk.empty()) return;
    if (add_newline && !dst.empty() && dst.back() != '\n') {
      if (outputBytesLocked() >= max_output_bytes_) {
        output_truncated_ = true;
        return;
      }
      dst.push_back('\n');
    }
    // inspect 与 print 共用同一份输出预算；目标缓冲为空而另一路非空时，合并输出还会插入一个换行分隔符
    size_t used = outputBytesLocked();
    const bool other_has_data = (&dst == &inspect_buf_) ? !print_buf_.empty() : !inspect_buf_.empty();
    if (dst.empty() && other_has_data) ++used;
    if (used >= max_output_bytes_) {
      output_truncated_ = true;
      return;
    }
    const size_t remain = max_output_bytes_ - used;
    if (chunk.size() <= remain) {
      dst.append(chunk);
    } else {
      dst.append(utf::capUtf8Prefix(chunk, remain));
      output_truncated_ = true;
    }
  }

  // 当前两路缓冲合并后的总字节数（含合并时插入的换行分隔符）
  size_t outputBytesLocked() const {
    size_t n = inspect_buf_.size() + print_buf_.size();
    if (!inspect_buf_.empty() && !print_buf_.empty()) ++n;
    return n;
  }

  std::vector<PtcSubCallOutcome> invokeBatchInternal(const std::vector<PtcSubCallSpec>& specs) {
    std::vector<PtcSubCallOutcome> out;
    if (specs.empty()) return out;

    // 1) 严格按提交顺序核扣总调用额度（超限立即置位不可捕获中止标志，整批拒绝派发）
    std::vector<SubCallWaveItem> admitted;
    admitted.reserve(specs.size());
    bool hit_quota = false;
    for (const auto& s : specs) {
      if (run_stop_.stop_requested()) break;
      const int64_t seq = sub_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
      if (max_sub_calls_ > 0 && seq > max_sub_calls_) {
        hit_quota = true;
        {
          std::scoped_lock lk(abort_mu_);
          if (quota_abort_msg_.empty()) {
            quota_abort_msg_ =
                "CODE_RUN_FAILED: run_code exceeded its limit of " + std::to_string(max_sub_calls_) +
                " tool calls; call " + std::to_string(seq) +
                " was not dispatched. The run_code program may contain an infinite loop.";
          }
        }
        break;
      }
      admitted.push_back(SubCallWaveItem{
          root_call_id_ + ":ptc:" + std::to_string(seq),
          s.tool_name,
          s.args.is_object() ? s.args : nlohmann::json::object(),
      });
    }

    if (hit_quota || admitted.empty()) {
      const std::string why = abortReason();
      out.push_back(PtcSubCallOutcome{false, specs.front().tool_name,
                                      why.empty() ? "Subcall aborted" : why, nullptr, std::nullopt});
      return out;
    }

    dispatched_count_.fetch_add(static_cast<int64_t>(admitted.size()), std::memory_order_relaxed);
    BatchExecutionEnv sub_env = env_;
    sub_env.max_parallel = max_parallel_;
    {
      std::scoped_lock lk(out_mu_);
      sub_env.loaded_mcp_tools = session_loaded_mcp_tools_;
    }
    const bool has_human_interaction = std::any_of(
        admitted.begin(), admitted.end(),
        [](const SubCallWaveItem& it) { return isHumanInteractionTool(it.tool_name); });
    struct InteractionPauseGuard {
      std::shared_ptr<PtcWatchdogController> ctrl;
      bool paused = false;
      InteractionPauseGuard(std::shared_ptr<PtcWatchdogController> c, bool enable) : ctrl(std::move(c)) {
        if (enable && ctrl) paused = ctrl->pauseForInteraction();
      }
      ~InteractionPauseGuard() {
        if (paused && ctrl) ctrl->resumeAfterInteraction();
      }
    } pause_guard(watchdog_, has_human_interaction);

    const std::optional<std::chrono::steady_clock::time_point> wave_deadline =
        (has_human_interaction || !watchdog_) ? std::nullopt
                                              : std::optional<std::chrono::steady_clock::time_point>(
                                                    watchdog_->currentDeadline());
    std::unique_ptr<WatchdogPausingInteractionGate> interaction_proxy;
    if (sub_env.interaction && watchdog_ && !has_human_interaction) {
      interaction_proxy = std::make_unique<WatchdogPausingInteractionGate>(sub_env.interaction, watchdog_);
      sub_env.interaction = interaction_proxy.get();
    }
    auto results = executeGuardedSubCallWave(root_call_id_, admitted, sub_env, run_stop_, caller_label_, wave_deadline);

    out.reserve(results.size());
    for (size_t i = 0; i < results.size(); ++i) {
      auto& tr = results[i];
      PtcSubCallOutcome item;
      item.ok = !tr.is_error;
      item.tool_name = admitted[i].tool_name;
      item.output = tr.output;

      // 优先透传任意合法 JSON 类型的 program_value（含对象、数组与标量），不污染返回字段
      if (tr.program_value.has_value()) {
        item.value = *tr.program_value;
      } else if (tr.meta.has_value() && tr.meta->is_object()) {
        nlohmann::json cleaned = nlohmann::json::object();
        for (auto it = tr.meta->begin(); it != tr.meta->end(); ++it) {
          if (it.key() != "diffs") cleaned[it.key()] = it.value();
        }
        if (!cleaned.contains("output")) cleaned["output"] = tr.output;
        item.value = std::move(cleaned);
      } else {
        item.value = nlohmann::json{{"output", tr.output}};
      }

      // read_image 与 computer_use(screenshot) 返回 Image 句柄，仅在脚本显式 inspect(img) 时才进入模型视觉上下文
      const bool maps_to_image =
          (item.tool_name == "read_image") ||
          ((item.tool_name == "computer_use" || item.tool_name == "cua") && tr.meta.has_value() &&
           tr.meta->is_object() && tr.meta->value("cardType", std::string{}) == "computer_use_screenshot");
      if (item.ok) {
        for (const auto& blk : tr.extra_blocks) {
          if (blk.type != llm::ContentBlock::Type::Image || blk.image_hash.empty()) continue;
          if (maps_to_image) {
            PtcImageInfo info;
            info.attachment_id = blk.image_hash;
            info.media_type = blk.image_media_type.empty() ? "image/png" : blk.image_media_type;
            if (tr.meta.has_value() && tr.meta->is_object()) {
              info.path = tr.meta->value("path", std::string{});
              info.width = tr.meta->value("width", 0);
              info.height = tr.meta->value("height", 0);
            }
            if (info.path.empty() && env_.attachments && !blk.image_hash.empty()) {
              info.path = dsh::utf::wideToUtf8(env_.attachments->objectPath(blk.image_hash).wstring());
            }
            item.image = std::move(info);
            break;
          }
          recordInspectImage(blk.image_hash, blk.image_media_type);
        }
      }

      {
        std::scoped_lock lk(out_mu_);
        if (tr.conclude_turn) conclude_turn_ = true;
        if (tr.next_plan_mode.has_value()) next_plan_mode_ = tr.next_plan_mode;
        if (tr.meta.has_value() && tr.meta->is_object() &&
            tr.meta->value("cardType", std::string{}) == "plan_review") {
          promoted_plan_review_ = *tr.meta;
        }
        // 实时吸收子调用按需加载的 MCP 工具，使同一 run_code 后续波次立即可用并提升至外层 meta
        if (!tr.is_error && tr.meta.has_value() && tr.meta->is_object() &&
            tr.meta->contains("loadedTools") && (*tr.meta)["loadedTools"].is_array()) {
          for (const auto& lt : (*tr.meta)["loadedTools"]) {
            if (!lt.is_string()) continue;
            const auto& tname = lt.get_ref<const std::string&>();
            if (tname.empty()) continue;
            session_loaded_mcp_tools_.insert(tname);
            if (newly_loaded_mcp_tools_set_.insert(tname).second) {
              newly_loaded_mcp_tools_.push_back(tname);
            }
          }
        }
        for (auto& dm : tr.deferred_messages) {
          deferred_messages_.push_back(std::move(dm));
        }
      }

      out.push_back(std::move(item));
    }
    return out;
  }

  std::string root_call_id_;
  const BatchExecutionEnv& env_;
  std::stop_token turn_stop_;
  std::stop_token run_stop_;
  std::shared_ptr<PtcWatchdogController> watchdog_;
  int64_t timeout_ms_ = 120'000;
  int64_t max_sub_calls_ = 2048;
  size_t max_parallel_ = 10;
  size_t max_output_bytes_ = 65'536;
  std::string caller_label_ = "run_code";

  std::atomic<int64_t> sub_seq_{0};
  std::atomic<int64_t> dispatched_count_{0};
  mutable std::mutex abort_mu_;
  std::string quota_abort_msg_;

  mutable std::mutex out_mu_;
  std::string inspect_buf_;
  std::string print_buf_;
  bool output_truncated_ = false;
  bool conclude_turn_ = false;
  std::optional<bool> next_plan_mode_;
  std::vector<llm::ContentBlock> inspected_images_;
  std::vector<llm::Message> deferred_messages_;
  std::optional<nlohmann::json> promoted_plan_review_;
  std::unordered_set<std::string> session_loaded_mcp_tools_;
  std::vector<std::string> newly_loaded_mcp_tools_;
  std::unordered_set<std::string> newly_loaded_mcp_tools_set_;
};

}  // namespace

llm::ToolSchema PtcToolExecutor::runCodeSchema(const PtcExecutorConfig& cfg) {
  return {
      "run_code",
      "Execute an erasable TypeScript program in a persistent ES2023 Scoped REPL against the declared `tools.*` SDK. "
      "Top-level declarations and `await` work; top-level `return` is not supported; code runs in strict mode with "
      "type annotations stripped (no `enum`, `namespace`, `import`, `require`, or `node:fs` — perform all workspace "
      "and shell I/O through `tools.*`). Top-level variables, functions, and classes persist across `run_code` calls "
      "in the same session and may be redeclared cleanly. Emit selected summaries or `Image` values via "
      "`inspect(...values)` (do not use `console`). When writing multiline file content in code, assemble lines as an "
      "array joined with `'\\n'` rather than giant raw template literals to avoid escaping bugs.",
      {{"type", "object"},
       {"properties", {
           {"code", {{"type", "string"},
                     {"description", "Erasable TypeScript REPL statements to execute (top-level `await` supported; emit output with `inspect(...)`)."}}},
           {"description", {{"type", "string"},
                            {"description", "Clear, concise description of what this program does in active voice, 5-10 words (shown in the UI)."}}},
           {"timeoutMs", {{"type", "integer"},
                          {"description", "Positive elapsed-time budget in milliseconds, including nested tool and approval waits. Default " +
                                              std::to_string(cfg.default_timeout_ms) + "; capped at " +
                                              std::to_string(cfg.max_timeout_ms) + "."}}},
           {"sandbox_permissions", {{"type", "string"},
                                    {"enum", nlohmann::json::array({"workspace-write", "danger-full-access", "use_default", "require_escalated"})},
                                    {"description", "Narrowest wider sandbox mode for a one-shot retry after a sandbox denial; requires justification and approval."}}},
           {"justification", {{"type", "string"},
                              {"description", "Required with sandbox_permissions: one sentence for the user explaining why wider access is needed."}}},
       }},
       {"required", nlohmann::json::array({"code", "description"})}},
  };
}

std::string PtcToolExecutor::buildSystemSdkPrompt(const ToolRegistry& tools,
                                                  const ToolActivationContext& act_ctx,
                                                  const ScopedToolFilter& filter) {
  ScopedToolFilter sdk_filter = filter;
  auto schemas = tools.schemasFor(act_ctx, &sdk_filter);
  // 主 tools:sdk 剔除通过 load_tools 按需加载的 MCP 工具，避免中途加载破坏首轮前缀 KV Cache
  std::erase_if(schemas, [&](const llm::ToolSchema& sc) {
    return isLoadedOnDemandMcpTool(sc.name, act_ctx);
  });
  std::sort(schemas.begin(), schemas.end(),
            [](const llm::ToolSchema& a, const llm::ToolSchema& b) { return a.name < b.name; });

  bool has_bash = false;
  for (const auto& sc : schemas) {
    if (sc.name == "bash") {
      has_bash = true;
      break;
    }
  }

  std::ostringstream ss;
  ss << "## Writing code for run_code\n\n"
     << "`run_code` takes two required arguments: `code`, TypeScript REPL statements (erasable syntax only — no `enum` "
     << "or namespaces; type annotations are advisory, the code runs type-stripped; top-level declarations and `await` "
     << "are supported; top-level `return` is not supported), and `description`, a short summary of what the program does. "
     << "The declarations below are SDK bindings for this program. A declaration does not make its name a directly callable tool; "
     << "only `run_code` may be called directly.";
  if (has_bash) {
    ss << " When no separate `bash` schema is supplied, invoke a declared `bash` binding inside `run_code`:\n\n"
       << "`run_code({ code: \"inspect(await tools.bash({ description: 'Show current directory', command: 'pwd' }))\", "
       << "description: \"Show current directory\" })`";
  }

  ss << "\n\nInside the program:\n\n"
     << "- Call tools as `await tools.name(args)` — quoted access for exotic names: `tools[\"my-tool\"](args)`. "
     << "Every call resolves to its declared value, which may be an `Image`. Tool arguments must be a lossless JSON object.\n"
     << "- A FAILED tool call rejects with `ToolCallError`, whose `toolName` identifies the failed tool and whose `message` "
     << "is human-readable — `try/catch` it to handle and continue.\n"
     << "- Independent read-only calls MAY overlap under `Promise.all` (up to 10 safe calls run concurrently; mutating calls "
     << "run alone, in submission order). Sequence dependent work with `await`.\n"
     << "- Show selected values and images with `inspect(...values)` (do not use `console`); every other intermediate result "
     << "stays out of the conversation, so extract just what you need.\n"
     << "- Inspecting a raw tool result directly shows its rendered text; for example, "
     << "`inspect(await tools.read({ file_path: 'README.md' }))` prints its line-numbered content, while "
     << "`inspect({ ...res })` or `inspect(res.lines)` prints structured fields.\n"
     << "- State retention & sandbox: the program runs in strict mode inside an embedded ES2023 sandbox (no `node:fs`, "
     << "`require`, or `import`; perform all workspace and shell I/O through `tools.*`). Top-level variables, functions, and "
     << "classes persist across `run_code` calls within the same Agent session, and each call may redeclare previous names "
     << "cleanly. A run that uses a temporary environment (an escalated outer run or a re-entrant nested run) does not retain "
     << "variables. Programs run in a separate OS worker process; tools.* calls execute back in the host under its sandbox policy.\n\n"
     << "Program-only SDK bindings:\n\n"
     << "```ts\n"
     << "type JsonValue = null | boolean | number | string | JsonValue[] | { [key: string]: JsonValue };\n\n"
     << "declare class Image {\n"
     << "  private constructor();\n"
     << "  readonly attachmentId: string;\n"
     << "  readonly path: string;\n"
     << "  readonly width: number;\n"
     << "  readonly height: number;\n"
     << "  readonly mediaType: string;\n"
     << "}\n\n"
     << "declare function inspect(...values: unknown[]): void;\n\n"
     << "declare class ToolCallError extends Error {\n"
     << "  readonly name: \"ToolCallError\";\n"
     << "  readonly toolName: string;\n"
     << "}\n"
     << "```\n\n"
     << renderToolSdkSections(tools, schemas);

  return ss.str();
}

std::vector<PtcMcpSdkSection> PtcToolExecutor::buildLoadedMcpSdkSections(
    const ToolRegistry& tools,
    const ToolActivationContext& act_ctx,
    const ScopedToolFilter& filter) {
  std::vector<PtcMcpSdkSection> sections;
  if (act_ctx.loaded_mcp_tools.empty()) return sections;

  ScopedToolFilter sdk_filter = filter;
  const auto active = tools.schemasFor(act_ctx, &sdk_filter);

  std::map<std::string, std::vector<llm::ToolSchema>> by_server;
  for (const auto& sc : active) {
    if (!isLoadedOnDemandMcpTool(sc.name, act_ctx)) continue;
    const std::string_view srv = extractMcpServerName(sc.name);
    if (!srv.empty()) {
      by_server[std::string(srv)].push_back(sc);
    }
  }

  for (auto& [server, srv_schemas] : by_server) {
    std::sort(srv_schemas.begin(), srv_schemas.end(),
              [](const llm::ToolSchema& a, const llm::ToolSchema& b) { return a.name < b.name; });
    std::ostringstream ss;
    ss << "### Loaded MCP tools SDK (" << server << ")\n\n"
       << "The following on-demand tools from MCP server `" << server
       << "` are now available on `tools.*` inside `run_code`:\n\n"
       << renderToolSdkSections(tools, srv_schemas);
    sections.push_back(PtcMcpSdkSection{
        server,
        "tools:sdk:mcp:" + server,
        ss.str(),
    });
  }
  return sections;
}

ToolResult PtcToolExecutor::executeRunCode(const std::string& root_call_id,
                                           const nlohmann::json& parsed_args,
                                           const BatchExecutionEnv& env,
                                           std::stop_token call_stop,
                                           const PtcExecutorConfig& cfg,
                                           std::string_view caller_label) {
  if (!env.ptc_runtime) {
    return {"CODE_RUN_UNAVAILABLE: PTC runtime is not mounted in current host", true};
  }
  if (!parsed_args.is_object()) {
    return {"INVALID_ARGS: run_code arguments must be a JSON object", true};
  }
  const std::string code = parsed_args.value("code", std::string{});
  const std::string desc = parsed_args.value("description", std::string{});
  const bool blank_desc = std::all_of(desc.begin(), desc.end(), [](unsigned char c) { return std::isspace(c) != 0; });
  if (code.empty() || blank_desc) {
    return {"INVALID_ARGS: Both 'code' and non-empty 'description' are required for run_code", true};
  }

  int64_t eff_timeout = cfg.default_timeout_ms;
  const char* timeout_key = parsed_args.contains("timeoutMs") ? "timeoutMs"
                            : (parsed_args.contains("timeout_ms") ? "timeout_ms" : nullptr);
  if (timeout_key != nullptr) {
    if (!parsed_args[timeout_key].is_number_integer()) {
      return {"INVALID_ARGS: '" + std::string(timeout_key) + "' must be a positive integer", true};
    }
    const int64_t req_t = parsed_args[timeout_key].get<int64_t>();
    if (req_t <= 0) {
      return {"INVALID_ARGS: '" + std::string(timeout_key) + "' must be > 0", true};
    }
    eff_timeout = std::min(req_t, cfg.max_timeout_ms);
  }

  const int64_t max_sub_calls = std::max<int64_t>(
      1, static_cast<int64_t>(std::floor((static_cast<double>(eff_timeout) / 60'000.0) *
                                         static_cast<double>(cfg.max_sub_calls_per_minute))));

  const auto t0 = std::chrono::steady_clock::now();
  const auto deadline = t0 + std::chrono::milliseconds(eff_timeout);
  auto run_stop_src = std::make_shared<std::stop_source>();
  std::stop_callback turn_cancel_forward(call_stop, [run_stop_src]() {
    run_stop_src->request_stop();
  });
  // 独占挂接可暂停的精确超时看门狗：正常按 eff_timeout 准时唤醒，人工交互期间自动冻结预算时钟
  auto watchdog = std::make_shared<PtcWatchdogController>(run_stop_src, deadline);
  watchdog->start();
  struct WatchdogStopGuard {
    std::shared_ptr<PtcWatchdogController> ctrl;
    ~WatchdogStopGuard() {
      if (ctrl) ctrl->stop();
    }
  } watchdog_guard{watchdog};

  PtcCallBridge bridge(root_call_id, env, call_stop, run_stop_src->get_token(), watchdog,
                       eff_timeout, max_sub_calls, cfg.max_parallel_sub_calls, cfg.max_output_bytes,
                       std::string(caller_label));

  PtcProgramRequest req;
  req.session_id = env.session.session_id;
  req.state_owner = env.ptc_state_owner.empty() ? env.session.session_id : env.ptc_state_owner;
  req.ephemeral = env.ptc_escalated;
  req.code = code;
  req.description = desc;
  // 收集当前激活工具声明的 PTC JS 门面脚本（如 globalThis.cua），由 QuickJS 按会话惰性安装一次
  if (env.tools) {
    ToolActivationContext act_ctx;
    act_ctx.preset = env.preset;
    act_ctx.caller_tool = std::string(caller_label);
    act_ctx.delegation_depth = env.session.delegation_depth;
    act_ctx.plan_mode = env.session.plan_mode;
    act_ctx.model_supports_images = env.model_supports_images;
    act_ctx.team_mode = env.team_mode;
    act_ctx.loaded_skills = env.loaded_skills;
    act_ctx.session_id = env.session.session_id;
    act_ctx.loaded_mcp_tools = env.loaded_mcp_tools;
    act_ctx.plan_entered = env.plan_entered;
    for (const auto& sc : env.tools->schemasFor(act_ctx, &env.tool_filter)) {
      if (auto t = env.tools->find(sc.name)) {
        std::string fjs = t->ptcFacadeBootstrapJs();
        if (!fjs.empty()) req.facade_bootstraps.emplace_back(sc.name, std::move(fjs));
        for (auto& m : t->ptcHostModules()) {
          if (!m.specifier.empty() && !m.source.empty()) req.host_modules.push_back(std::move(m));
        }
      }
    }
  }
  // 宿主固定引导脚本（如 cua_run_code 的对象 API 初始化）同样在会话环境首次运行前安装，避免拼入用户源码
  for (const auto& [name, js] : cfg.facade_bootstraps) {
    if (!name.empty() && !js.empty()) req.facade_bootstraps.emplace_back(name, js);
  }
  // JS 引擎侧超时放宽为 24h 兜底，由上方 PtcWatchdogController 统一掌管含人工交互豁免的权威计时
  req.timeout_ms = std::max<int64_t>(eff_timeout, 24LL * 60LL * 60LL * 1000LL);
  PtcProgramResult run_res = env.ptc_runtime->runProgram(req, bridge, run_stop_src->get_token());
  watchdog->stop();
  const int64_t elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

  std::string body = bridge.buildCombinedOutput();
  const bool truncated = bridge.outputTruncated();

  ToolResult out;
  out.conclude_turn = bridge.concludeTurn();
  out.next_plan_mode = bridge.takeNextPlanMode();
  out.extra_blocks = bridge.takeImages();
  out.deferred_messages = bridge.takeDeferredMessages();

  nlohmann::json meta = {
      {"cardType", "ptc"},
      {"description", desc},
      {"subCallCount", bridge.subCallCount()},
      {"durationMs", elapsed_ms},
      {"outputTruncated", truncated},
  };
  if (auto plan_rev = bridge.takePromotedPlanReview(); plan_rev.has_value()) {
    meta["planReview"] = std::move(*plan_rev);
  }
  if (auto loaded_tools = bridge.takeNewlyLoadedMcpTools(); !loaded_tools.empty()) {
    meta["loadedTools"] = std::move(loaded_tools);
  }

  if (bridge.quotaExceeded()) {
    out.is_error = true;
    out.output = bridge.abortReason();
    if (!body.empty()) out.output += "\n\n[Captured output before abort]\n" + body;
  } else if (watchdog->isTimedOut() && !call_stop.stop_requested()) {
    out.is_error = true;
    out.output = bridge.abortReason();
    if (!body.empty()) out.output += "\n\n[Captured output before timeout]\n" + body;
  } else if (!run_res.ok) {
    out.is_error = true;
    out.output = run_res.error_detail.empty() ? (run_res.error_code + ": Program execution failed")
                                              : run_res.error_detail;
    if (run_res.ephemeral) {
      out.output += "\nNote: this program ran in a temporary environment without the retained variables "
                    "of an enclosing or escalated run.";
    }
    if (!body.empty()) out.output += "\n\n[Captured output before error]\n" + body;
  } else {
    out.is_error = false;
    if (!body.empty()) {
      out.output = std::move(body);
    } else if (!out.extra_blocks.empty()) {
      out.output = "(inspected " + std::to_string(out.extra_blocks.size()) + " image(s))";
    } else {
      out.output = "(run_code completed with no output)";
    }
    if (truncated) {
      out.output += "\n\n[Notice: outputTruncated=true — read current state if needed without repeating completed actions.]";
    }
  }
  out.meta = std::move(meta);
  return out;
}

}  // namespace dsh::agent
