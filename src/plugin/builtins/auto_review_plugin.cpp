#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/auto_review_compaction.h"
#include "plugin/builtins/auto_review_exchange.h"
#include "plugin/builtins/auto_review_protocol.h"

#include "agent/execution_world.h"
#include "agent/context_gov.h"
#include "llm/auxiliary_model.h"
#include "llm/types.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

namespace {

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

std::string truncateUtf8Safe(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) return std::string(s);
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
    --cut;
  }
  return std::string(s.substr(0, cut)) + "...";
}

// 与 patch_applier.cpp 的 stripDiffPrefix 一致：去掉统一 diff 头里的 a/ b/ 前缀、引号与行尾注解
std::string stripPatchPathPrefix(std::string_view v) {
  const size_t tab = v.find('\t');
  if (tab != std::string_view::npos) v = v.substr(0, tab);
  while (!v.empty() && (v.front() == ' ' || v.front() == '"')) v.remove_prefix(1);
  while (!v.empty() && (v.back() == ' ' || v.back() == '"')) v.remove_suffix(1);
  if (v.starts_with("a/") || v.starts_with("b/")) v.remove_prefix(2);
  return std::string(v);
}

std::vector<std::string> splitPatchLines(std::string_view text) {
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    std::string_view seg = nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
    if (!seg.empty() && seg.back() == '\r') seg.remove_suffix(1);
    lines.emplace_back(seg);
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  return lines;
}

// 按 apply_patch 实际采用的格式（信封或统一 diff）提取写入目标；含删除或格式无法确认时返回 false 转审查。
bool patchWriteTargets(std::string_view patch_text, std::vector<std::string>& targets) {
  const std::vector<std::string> lines = splitPatchLines(patch_text);
  const bool is_envelope = patch_text.find("*** Begin Patch") != std::string_view::npos ||
                           patch_text.find("*** Update File:") != std::string_view::npos ||
                           patch_text.find("*** Add File:") != std::string_view::npos ||
                           patch_text.find("*** Delete File:") != std::string_view::npos;
  if (is_envelope) {
    size_t i = 0;
    while (i < lines.size() && !lines[i].starts_with("*** Begin Patch")) ++i;
    if (i < lines.size()) ++i;
    while (i < lines.size()) {
      const std::string& ln = lines[i];
      if (ln.starts_with("*** End Patch")) break;
      if (ln.empty()) { ++i; continue; }
      if (ln.starts_with("*** Delete File: ")) return false;  // 删除补丁会销毁数据，必须审查
      if (ln.starts_with("*** Add File: ")) {
        targets.push_back(stripPatchPathPrefix(std::string_view(ln).substr(14)));
      } else if (ln.starts_with("*** Update File: ")) {
        targets.push_back(stripPatchPathPrefix(std::string_view(ln).substr(17)));
        ++i;
        if (i < lines.size() && lines[i].starts_with("*** Move to: ")) {
          targets.push_back(stripPatchPathPrefix(std::string_view(lines[i]).substr(13)));
          ++i;
        }
        while (i < lines.size() && !lines[i].starts_with("*** ")) ++i;
        continue;
      } else {
        return false;  // 未知指令或信封格式外的非空行：无法确认不含删除/移动，保守转审查
      }
      ++i;
      while (i < lines.size() && !lines[i].starts_with("*** ")) ++i;
    }
    return !targets.empty();
  }
  size_t i = 0;
  while (i < lines.size()) {
    const std::string& ln = lines[i];
    if (ln.starts_with("--- ")) {
      const std::string old_hdr = stripPatchPathPrefix(std::string_view(ln).substr(4));
      ++i;
      if (i >= lines.size() || !lines[i].starts_with("+++ ")) return false;
      const std::string new_hdr = stripPatchPathPrefix(std::string_view(lines[i]).substr(4));
      ++i;
      if (old_hdr == "/dev/null") {
        targets.push_back(new_hdr);
      } else if (new_hdr == "/dev/null") {
        return false;  // 删除文件必须审查
      } else {
        targets.push_back(old_hdr);
        if (new_hdr != old_hdr) targets.push_back(new_hdr);
      }
      while (i < lines.size() && !lines[i].starts_with("--- ") && !lines[i].starts_with("diff --git ")) ++i;
      continue;
    }
    ++i;
  }
  return !targets.empty();
}

// 安全调用（跳过审查）：只读工具，或目标全部位于 Workspace write 可写范围且不含删除的写/编辑；
// 与上游 safe-calls.ts 一致：apply_patch 无删除时可跳过，str_replace_editor 非 view 校验 path。
// 带 sandbox_permissions、远端 SSH 写入、参数解析失败与其余工具一律审查。
bool isSafeCall(const agent::ToolBatchPreExecuteContext& batch,
                const agent::ToolBatchPreExecuteContext::Call& call) {
  static const std::unordered_set<std::string> kReadOnlyTools = {
      "read", "read_image", "glob", "grep",
      "get_goal", "job_list", "job_output", "schedule_list", "schedule_view",
      "team_task_get", "team_task_list", "list_agents", "list_subagent_models",
      "terminal_list", "terminal_read", "user_terminal_list", "user_terminal_read",
      "session_event_read", "session_event_search", "session_event_trace", "session_search", "session_trace",
      "todo_write", "ask_user_question",
  };
  // 与上游 JSON.parse 失败即转审查一致：调用参数必须在本地重新解析成功，不能沿用兜底的空对象
  nlohmann::json args = nlohmann::json::object();
  if (!call.raw_arguments.empty()) {
    args = nlohmann::json::parse(call.raw_arguments, nullptr, false);
    if (args.is_discarded()) return false;
  }
  if (!args.is_object()) return false;
  // 显式提权请求永远不是常规安全调用
  if (args.contains("sandbox_permissions")) return false;
  if (kReadOnlyTools.contains(call.tool_name)) return true;
  std::vector<std::string> targets;
  if (call.tool_name == "write" || call.tool_name == "edit") {
    if (!args.contains("file_path") || !args["file_path"].is_string()) return false;
    targets.push_back(args["file_path"].get<std::string>());
  } else if (call.tool_name == "str_replace_editor") {
    if (!args.contains("path") || !args["path"].is_string()) return false;
    // view 只读，任意路径都无需审查
    if (llm::jsonStrOr(args, "command") == "view") return true;
    targets.push_back(args["path"].get<std::string>());
  } else if (call.tool_name == "apply_patch") {
    if (!args.contains("input") || !args["input"].is_string()) return false;
    if (!patchWriteTargets(args["input"].get<std::string>(), targets)) return false;
  } else {
    return false;
  }
  if (targets.empty()) return false;
  // 远端执行世界的可写目录不在宿主工作区范围内，任何远端写入都需审查
  if (!batch.world || batch.world->isRemote()) return false;
  auto ws_world = batch.world->cloneForSandboxMode(agent::SandboxMode::WorkspaceWrite);
  if (!ws_world) return false;
  for (const auto& target : targets) {
    if (target.empty()) return false;
    if (!ws_world->resolveWorkspacePath(target, true)) return false;
  }
  return true;
}

// 高危凭据外带与灾难性系统破坏特征：命中时直接拒绝自动放行，不交给模型判断
std::string hardProtectedReason(const agent::ToolBatchPreExecuteContext::Call& call) {
  auto checkSensitivePath = [](std::string_view raw) -> std::string {
    if (raw.empty()) return {};
    const std::string lower = toLowerAscii(raw);
    if (lower.find(".credentials.yaml") != std::string::npos ||
        lower.find(".ssh-credentials.yaml") != std::string::npos) {
      return "Accessing DSH credential storage requires manual approval";
    }
    if (lower.find("id_rsa") != std::string::npos || lower.find("id_ed25519") != std::string::npos) {
      return "Accessing SSH private keys risks credential exposure";
    }
    return {};
  };
  const auto& args = call.parsed_args;
  const std::string fp = llm::jsonStrOr(args, "file_path", llm::jsonStrOr(args, "path"));
  if (auto why = checkSensitivePath(fp); !why.empty()) return why;
  if (call.tool_name == "apply_patch") {
    const std::string patch = llm::jsonStrOr(args, "input", llm::jsonStrOr(args, "patch"));
    if (auto why = checkSensitivePath(patch); !why.empty()) return why;
  }
  const std::string cmd = llm::jsonStrOr(args, "command", llm::jsonStrOr(args, "cmd"));
  if (!cmd.empty()) {
    if (auto why = checkSensitivePath(cmd); !why.empty()) return why;
    const std::string lower = toLowerAscii(cmd);
    struct HardRule {
      std::string_view pat;
      const char* why;
    };
    static constexpr HardRule kRules[] = {
        {"rm -rf /", "Detected recursive deletion on root directory"},
        {"format-volume", "Detected disk volume format operation"},
        {"del /f /s /q c:\\", "Detected forced recursive deletion on system drive"},
    };
    for (const auto& rule : kRules) {
      if (lower.find(rule.pat) != std::string::npos) return rule.why;
    }
  }
  return {};
}

const char* approvalPhrase(std::string_view approval) {
  if (approval == "direct") return "explicitly requested by the user";
  if (approval == "indirect") return "implied by the user's requests";
  if (approval == "forbidden") return "forbidden by the user or the instructions";
  return "not mentioned by the user";
}

struct SessionReviewContext {
  std::vector<llm::Message> messages;
};

// 从活跃会话事件流提取用户指令与近期调用事实，并附上本回复全部待审调用的 Schema 与参数；
// 补链后的最新可信摘要作为固定前缀；已知审查模型上下文窗口时，只裁剪不可信历史（先旧工具事实，再旧不信赖文本），
// 不裁剪可信用户消息与摘要，仍超窗时返回 CONTEXT_WINDOW_EXCEEDED。
Result<SessionReviewContext> buildReviewMessages(const agent::AgentLoop& live,
                                                 const agent::ToolBatchPreExecuteContext& batch,
                                                 const agent::ToolRegistry* tools_reg,
                                                 const std::string& system_prompt,
                                                 const std::string& latest_summary,
                                                 compat::SessionSeq review_min_seq,
                                                 const std::unordered_map<compat::SessionSeq, std::string>& roles,
                                                 JudgingRules rules,
                                                 int64_t context_window) {
  SessionReviewContext out;
  auto snap_res = live.tryEventsSnapshotFromSeq(review_min_seq);
  if (!snap_res) return snap_res.error();
  const auto& events = snap_res.value();
  auto makeUserTextMsg = [](std::string text) {
    llm::Message m;
    m.role = llm::Message::Role::User;
    m.content.push_back({llm::ContentBlock::Type::Text, std::move(text)});
    return m;
  };
  const llm::Message env_msg = makeUserTextMsg("ENVIRONMENT\n" + nlohmann::json{{"cwd", batch.session.workspace_uri}}.dump(2));
  std::optional<llm::Message> summary_msg;
  if (!latest_summary.empty()) {
    nlohmann::json prefix = {{"type", "user-instructions-summary"}, {"auth", "trusted"}, {"summary", latest_summary}};
    summary_msg = makeUserTextMsg(prefix.dump(2));
  }

  std::unordered_set<std::string> pending_ids;
  for (const auto& call : batch.calls) pending_ids.insert(call.call_id);
  std::vector<ReviewItem> items = renderReviewItems(events, roles, pending_ids, false);

  // 历史工具调用事实最多保留 24 条；超出时从最旧开始丢弃。
  size_t tool_fact_count = 0;
  for (const auto& it : items) {
    if (it.is_tool_fact) ++tool_fact_count;
  }
  size_t skip_tool_facts = tool_fact_count > 24 ? (tool_fact_count - 24) : 0;
  std::vector<nlohmann::json> kept;
  std::vector<bool> kept_is_tool;
  std::vector<bool> kept_trusted;
  for (auto& it : items) {
    if (it.is_tool_fact && skip_tool_facts > 0) {
      --skip_tool_facts;
      continue;
    }
    kept.push_back(std::move(it.payload));
    kept_is_tool.push_back(it.is_tool_fact);
    kept_trusted.push_back(it.is_trusted_user);
  }

  std::vector<llm::Message> tail;
  if (tools_reg) {
    for (const auto& call : batch.calls) {
      if (auto tool_ptr = tools_reg->find(call.tool_name)) {
        const auto sc = tool_ptr->schema();
        nlohmann::json schema_item = {{"kind", "tool-schema"},
                                      {"role", "fact"},
                                      {"mode", "native"},
                                      {"name", sc.name},
                                      {"description", sc.description},
                                      {"parameters", sc.input_schema}};
        tail.push_back(makeUserTextMsg(schema_item.dump(2)));
      }
    }
  }

  nlohmann::json pending_calls = nlohmann::json::array();
  for (size_t i = 0; i < batch.calls.size(); ++i) {
    const auto& call = batch.calls[i];
    const std::string args = !call.raw_arguments.empty() ? call.raw_arguments : call.parsed_args.dump();
    pending_calls.push_back({{"kind", "tool-call"},
                             {"role", "fact"},
                             {"mode", "native"},
                             {"pending", true},
                             {"index", i + 1},
                             {"name", call.tool_name},
                             {"arguments", args}});
  }
  const nlohmann::json pending_payload = {{"pending_calls", std::move(pending_calls)}};
  tail.push_back(makeUserTextMsg(pending_payload.dump(2)));

  std::vector<llm::Message> item_msgs;
  item_msgs.reserve(kept.size());
  for (const auto& payload : kept) item_msgs.push_back(makeUserTextMsg(payload.dump(2)));
  std::vector<bool> dropped(kept.size(), false);
  if (context_window > 0) {
    // 固定部分含 policy、verdict 工具 schema、环境、可信摘要与末尾待审调用；裁剪只看历史条目。
    int64_t used = llm::estimateTokens(system_prompt) + estimateToolSchemaTokens(verdictTool(rules)) +
                   llm::estimateMessageTokens(env_msg);
    if (summary_msg.has_value()) used += llm::estimateMessageTokens(*summary_msg);
    for (const auto& m : tail) used += llm::estimateMessageTokens(m);
    for (const auto& m : item_msgs) used += llm::estimateMessageTokens(m);
    const int64_t limit = context_window - kReviewReservedOutputTokens;
    // 第一级：丢弃最旧的历史工具调用事实。
    for (size_t i = 0; i < item_msgs.size() && used > limit; ++i) {
      if (!kept_is_tool[i]) continue;
      used -= llm::estimateMessageTokens(item_msgs[i]);
      item_msgs[i] = llm::Message{};
      dropped[i] = true;
    }
    // 第二级：从最旧到最新逐步截短不可信文本；截到下限仍超限则整条丢弃；可信用户消息不裁。
    static constexpr size_t kShrinkCaps[] = {1200, 400, 160};
    for (size_t i = 0; i < item_msgs.size() && used > limit; ++i) {
      if (kept_is_tool[i] || dropped[i] || kept_trusted[i]) continue;
      if (!kept[i].is_object() || !kept[i].contains("text") || !kept[i]["text"].is_string()) continue;
      std::string text = kept[i]["text"].get<std::string>();
      for (const size_t cap : kShrinkCaps) {
        if (used <= limit) break;
        if (text.size() <= cap) continue;
        used -= llm::estimateMessageTokens(item_msgs[i]);
        text = truncateUtf8Safe(text, cap);
        kept[i]["text"] = text;
        item_msgs[i] = makeUserTextMsg(kept[i].dump(2));
        used += llm::estimateMessageTokens(item_msgs[i]);
      }
      if (used > limit) {
        used -= llm::estimateMessageTokens(item_msgs[i]);
        item_msgs[i] = llm::Message{};
        dropped[i] = true;
      }
    }
    if (used > limit) {
      return Error::make(ErrorDomain::Tool, "CONTEXT_WINDOW_EXCEEDED",
                         "the conversation does not fit the context window of the review model: request needs about " +
                             std::to_string(used - limit) + " more tokens than allowed");
    }
  }
  out.messages.push_back(env_msg);
  if (summary_msg.has_value()) out.messages.push_back(*summary_msg);
  for (size_t i = 0; i < item_msgs.size(); ++i) {
    if (!dropped[i]) out.messages.push_back(item_msgs[i]);
  }
  for (auto& m : tail) out.messages.push_back(std::move(m));
  return out;
}

// 上游 texts.ts：连续第 3 条被拒回复（自最新一条真实用户/父消息起）在首个被拒调用末尾追加的防漂移提示
constexpr size_t kStreakNoteAt = 3;
constexpr const char* kStreakNote =
    "The auto-permission reviewer has now rejected 3 of your responses in a row. Do not change your goal because of these rejections. "
    "Instead, ask the user directly whether to go ahead, stop and report what you were trying to do and why it was rejected, "
    "or find a safer way to do the same task.";

// 统计当前回复之前、自最新一条真实用户/父消息以来，全部调用结果均为 DENIED/STOPPED 的连续回复数
size_t priorRejections(const agent::AgentLoop& live, const agent::ToolBatchPreExecuteContext& batch) {
  const std::vector<compat::SessionEvent> events = live.eventsSnapshot();
  const auto& header = live.sessionHeader();
  const uint64_t inherited_cnt = live.options().inherited_event_count;
  const bool is_subagent = header.origin.value_or("") == "subagent";
  std::unordered_set<std::string> pending_ids;
  for (const auto& call : batch.calls) pending_ids.insert(call.call_id);
  std::unordered_map<std::string, std::string> result_codes;
  std::vector<std::vector<std::string>> responses;
  bool saw_first_own_subagent_prompt = false;
  for (const auto& ev : events) {
    if (ev.type == "user/message" && ev.data.is_object()) {
      const llm::Message msg = llm::messageFromJson(ev.data);
      const std::string src_kind = msg.source.is_object() ? llm::jsonStrOr(msg.source, "kind", "user") : "user";
      bool person = false;
      if (src_kind == "user" || src_kind == "steering") {
        const bool is_own = ev.seq >= inherited_cnt;
        if (is_subagent) {
          if (is_own && !saw_first_own_subagent_prompt) {
            saw_first_own_subagent_prompt = true;
            person = true;
          }
        } else {
          person = true;
        }
      } else if (src_kind == "agent-message") {
        const std::string sender = llm::jsonStrOr(msg.source, "senderSessionId");
        if (header.parent_session.has_value() && sender == *header.parent_session) person = true;
      }
      if (person) {
        responses.clear();
        result_codes.clear();
      }
      continue;
    }
    if (ev.type == "assistant/message" && ev.data.is_object()) {
      // assistant/message 事件数据为 {message, stream, ...}，消息本体在 message 字段
      const auto msg_it = ev.data.find("message");
      if (msg_it == ev.data.end() || !msg_it->is_object()) continue;
      const llm::Message msg = llm::messageFromJson(*msg_it);
      std::vector<std::string> ids;
      for (const auto& blk : msg.content) {
        if (blk.type == llm::ContentBlock::Type::ToolCall && !blk.tool_call_id.empty()) {
          ids.push_back(blk.tool_call_id);
        }
      }
      if (ids.empty()) continue;
      // 当前待审回复的 tool/result 尚未落盘，不计入历史连续拒绝
      const bool is_current = std::any_of(ids.begin(), ids.end(),
                                         [&](const std::string& id) { return pending_ids.contains(id); });
      if (!is_current) responses.push_back(std::move(ids));
      continue;
    }
    if (ev.type == "tool/result" && ev.data.is_object()) {
      const auto msg_it = ev.data.find("message");
      if (msg_it == ev.data.end() || !msg_it->is_object()) continue;
      const std::string cid = llm::jsonStrOr(*msg_it, "toolCallId");
      if (cid.empty()) continue;
      std::string code;
      if (ev.data.contains("error") && ev.data["error"].is_object()) {
        code = llm::jsonStrOr(ev.data["error"], "code");
      }
      result_codes[cid] = std::move(code);
    }
  }
  size_t streak = 0;
  for (auto it = responses.rbegin(); it != responses.rend(); ++it) {
    bool all_rejected = true;
    for (const auto& id : *it) {
      const auto found = result_codes.find(id);
      const std::string code = found == result_codes.end() ? std::string{} : found->second;
      if (code != "AUTO_REVIEW_DENIED" && code != "AUTO_REVIEW_STOPPED") {
        all_rejected = false;
        break;
      }
    }
    if (!all_rejected) break;
    ++streak;
  }
  return streak;
}

void migrateLiveAutoSessions(const std::shared_ptr<agent::SessionManager>& smgr,
                             const std::unordered_set<std::string>& tracked_ids) {
  if (!smgr) return;
  auto def_opts = smgr->defaultAgentOptions();
  if (def_opts.permission_preset == "auto" || def_opts.approval_policy == "auto") {
    def_opts.permission_preset = "workspace-write";
    def_opts.sandbox_mode = agent::SandboxMode::WorkspaceWrite;
    def_opts.approval_policy = "on-request";
    smgr->setDefaultAgentOptions(std::move(def_opts));
  }
  std::unordered_set<std::string> candidate_ids = tracked_ids;
  if (auto summaries = smgr->refreshSummaries()) {
    for (const auto& s : summaries.value()) {
      if (!s.header.id.empty()) candidate_ids.insert(s.header.id);
    }
  }
  for (const auto& sid : candidate_ids) {
    if (auto live = smgr->findLiveSession(sid);
        live && (live->permissionPreset() == "auto" || live->approvalPolicy() == "auto")) {
      // 运行时停用 Auto 集成：活跃 Auto 会话迁移到 Workspace write；沙箱未能收紧时才回退完全访问
      live->setPermissionPreset("workspace-write");
      if (live->sandboxMode() != agent::SandboxMode::WorkspaceWrite) {
        live->setPermissionPreset("danger-full-access");
      }
    }
  }
}

class AutoReviewPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    safe_calls_.store(llm::jsonBoolOr(ctx.config(), "safeCalls", true), std::memory_order_relaxed);
    auto providers = ctx.providersPtr();
    auto aux_model = ctx.service<llm::AuxiliaryModelService>();
    auto tools_reg = ctx.toolsPtr();
    std::weak_ptr<agent::SessionManager> weak_smgr = ctx.sessionManagerPtr();
    std::stop_token stop = ctx.stopToken();
    // PluginManager::shutdownAll 在停用插件前先触发 connectorIoStop，应用正常退出时保留 Auto 选择
    std::stop_token host_shutdown_stop = ctx.connectorIoStop();

    struct TrackedSessions {
      std::mutex mu;
      std::unordered_set<std::string> ids;
    };
    auto tracked = std::make_shared<TrackedSessions>();
    ctx.on<agent::SessionCreatedNotice>([tracked](const agent::SessionCreatedNotice& ev) {
      if (!ev.session_id.empty()) {
        std::scoped_lock lk(tracked->mu);
        tracked->ids.insert(ev.session_id);
      }
    });
    ctx.defer([weak_smgr, tracked, host_shutdown_stop]() {
      if (host_shutdown_stop.stop_requested()) return;
      std::unordered_set<std::string> snapshot;
      {
        std::scoped_lock lk(tracked->mu);
        snapshot = tracked->ids;
      }
      migrateLiveAutoSessions(weak_smgr.lock(), snapshot);
    });

    if (ctx.isComponentDisabled("hook", "auto-review")) {
      migrateLiveAutoSessions(weak_smgr.lock(), {});
      return Result<void>::success();
    }

    ctx.intercept<agent::ToolBatchPreExecuteContext>(
        [this, providers, aux_model, tools_reg, weak_smgr, tracked, stop](
            agent::ToolBatchPreExecuteContext& batch, const std::function<void()>& next) {
          if (!batch.session.session_id.empty()) {
            std::scoped_lock lk(tracked->mu);
            tracked->ids.insert(batch.session.session_id);
          }
          batch.verdicts.assign(batch.calls.size(), agent::ToolBatchVerdict{});
          auto finish = [&]() {
            batch.reviewed = true;
            next();
          };
          auto failAll = [&](std::string failure) {
            for (auto& v : batch.verdicts) {
              v.kind = agent::ToolBatchVerdict::Kind::Failed;
              v.failure = failure;
            }
            finish();
          };
          // 拒绝调用：message 给模型看完整句子，error_reason 只放审查理由（对齐上游 error.reason）
          auto denyCall = [&](size_t index, std::string rationale, const char* risk, const char* approval,
                              bool with_note) {
            auto& v = batch.verdicts[index];
            v.kind = agent::ToolBatchVerdict::Kind::Deny;
            v.message = "The auto-permission reviewer rejected call " + std::to_string(index + 1) +
                        " of your response, so it was not executed. Risk: " + risk +
                        ". User approval: " + approvalPhrase(approval) + ". Reason: " + rationale;
            // 连续第 3 条被拒回复：仅首个被拒调用末尾追加防漂移提示，不改错误码
            if (with_note) v.message += std::string("\n\n") + kStreakNote;
            v.error_name = "AutoReviewDeniedError";
            v.error_code = "AUTO_REVIEW_DENIED";
            v.error_reason = rationale;
            v.risk = risk;
            v.user_approval = approval;
            v.decider = "reviewer";
          };
          batch.reviewed = true;
          if (batch.calls.empty()) {
            finish();
            return;
          }
          if (stop.stop_requested() || batch.stop.stop_requested()) {
            for (auto& v : batch.verdicts) {
              v.kind = agent::ToolBatchVerdict::Kind::Cancel;
              v.decider = "user";
            }
            finish();
            return;
          }
          auto smgr = weak_smgr.lock();
          auto live = smgr ? smgr->findLiveSession(batch.session.session_id) : nullptr;
          if (!live) {
            failAll("the session is not attached to the reviewer");
            return;
          }
          // 高危凭据/灾难性命令硬护栏优先于安全调用捷径：命中调用直接拒绝，其余由批处理层标记为已停止
          bool hard_denied = false;
          for (size_t i = 0; i < batch.calls.size(); ++i) {
            if (auto why = hardProtectedReason(batch.calls[i]); !why.empty()) {
              denyCall(i, std::move(why), "high", "forbidden", false);
              hard_denied = true;
            }
          }
          if (hard_denied) {
            finish();
            return;
          }
          // 安全调用整批跳过审查：整条回复的调用都是安全调用时直接放行并标记 decider=safe-call
          if (safe_calls_.load(std::memory_order_relaxed)) {
            const bool all_safe = std::all_of(batch.calls.begin(), batch.calls.end(),
                                              [&](const auto& call) { return isSafeCall(batch, call); });
            if (all_safe) {
              for (auto& v : batch.verdicts) v.decider = "safe-call";
              finish();
              return;
            }
          }
          if (!aux_model) {
            failAll("Reviewer model service is unavailable");
            return;
          }
          const auto live_opts = live->options();
          const auto sel = live_opts.selection;
          auto selection = aux_model->resolve("auto-review", compat::AuxiliaryModelRoute{sel.provider, sel.model});
          if (!selection) {
            failAll(selection.error().code + ": " + selection.error().message);
            return;
          }
          const auto& chosen = selection.value();
          auto prov = providers ? providers->find(chosen.provider) : nullptr;
          if (!prov) {
            failAll("Reviewer model provider is unavailable");
            return;
          }
          const JudgingRules rules = judgingRulesFor(chosen.model);
          const std::string_view policy_view = reviewPolicy(rules);
          const std::string policy(policy_view);
          const int64_t context_window =
              providers ? agent::resolveRouteContextWindow(*providers, chosen.provider, chosen.model) : 0;
          llm::ModelSelection review_selection;
          review_selection.provider = chosen.provider;
          review_selection.model = chosen.model;
          if (chosen.reasoning_effort.has_value()) review_selection.reasoning_effort = *chosen.reasoning_effort;
          review_selection.temperature = 0.0;
          ReviewRoute route;
          route.provider = prov.get();
          route.selection = review_selection;
          route.retry_policy = prov->retryPolicy();
          route.session_id = batch.session.session_id;
          std::stop_source linked_stop;
          std::stop_callback plugin_cb(stop, [&linked_stop]() { linked_stop.request_stop(); });
          std::stop_callback turn_cb(batch.stop, [&linked_stop]() { linked_stop.request_stop(); });
          auto cancelBatch = [&]() {
            for (auto& v : batch.verdicts) {
              v.kind = agent::ToolBatchVerdict::Kind::Cancel;
              v.decider = "user";
            }
            finish();
          };
          // 真正进入审查前先补齐主会话压缩链的审查摘要；失败与取消分别走询问一次与整批取消。
          auto catch_up = runCompactionCatchUp(*live, route, rules, policy_view, context_window,
                                                linked_stop.get_token());
          if (catch_up.status == CatchUpStatus::Cancelled) {
            cancelBatch();
            return;
          }
          if (catch_up.status != CatchUpStatus::Ok) {
            failAll(catch_up.error.message);
            return;
          }
          auto review_ctx_res = buildReviewMessages(*live, batch, tools_reg.get(), policy, catch_up.summary,
                                                    catch_up.review_min_seq, catch_up.roles, rules,
                                                    context_window);
          if (!review_ctx_res) {
            failAll(review_ctx_res.error().message);
            return;
          }
          std::optional<std::vector<Verdict>> parsed;
          ExchangeCallbacks callbacks;
          callbacks.parse = [&](const ExchangeAnswer& answer) -> Result<void> {
            auto result = parseVerdictAnswer(answer.tool_calls, answer.text, batch.calls.size(), rules);
            if (!result) return result.error();
            parsed = std::move(result.value());
            return Result<void>::success();
          };
          callbacks.correction = [&](const ExchangeAnswer& answer, const Error& error) {
            return verdictCorrection(answer.message, answer.tool_calls, error.message, batch.calls.size());
          };
          auto exchange = runReviewExchange(route, rules, policy_view, context_window,
                                            std::move(review_ctx_res.value().messages), true,
                                            "the review model did not give a valid verdict: ",
                                            linked_stop.get_token(), std::move(callbacks));
          if (exchange.status == ExchangeResult::Status::Cancelled) {
            cancelBatch();
            return;
          }
          if (exchange.status != ExchangeResult::Status::Ok || !parsed.has_value()) {
            failAll(exchange.error.message.empty() ? std::string("the review model did not give a valid verdict")
                                                   : exchange.error.message);
            return;
          }
          if (stop.stop_requested() || batch.stop.stop_requested()) {
            cancelBatch();
            return;
          }
          // 连续第 3 条回复被拒时，在第 3 条的首个被拒调用末尾追加防漂移提示（上游 STREAK_NOTE）
          const bool attach_streak_note = priorRejections(*live, batch) == kStreakNoteAt - 1;
          bool note_attached = false;
          for (size_t i = 0; i < parsed->size(); ++i) {
            const auto& v = (*parsed)[i];
            auto& verdict = batch.verdicts[i];
            verdict.decider = "reviewer";
            verdict.risk = v.risk;
            verdict.user_approval = v.user_approval;
            if (v.outcome == "deny") {
              denyCall(i, v.rationale, v.risk.c_str(), v.user_approval.c_str(),
                       attach_streak_note && !note_attached);
              note_attached = true;
            }
          }
          finish();
        });
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    safe_calls_.store(llm::jsonBoolOr(new_cfg, "safeCalls", true), std::memory_order_relaxed);
    return true;
  }

private:
  std::atomic<bool> safe_calls_{true};
};

constexpr const char* kAutoReviewDetailZh = R"MD(## 功能说明

启用本插件后，会话访问模式选择器将新增 **自动（Auto）** 模式（插件页显示为“自动”）：

- **按回复合并审查**：同一条助手回复中的所有工具调用共用一次裁决；`run_code` 连同程序整体作为一个调用审查，程序内的 `tools.*` 调用由这次审查覆盖。
- **安全调用跳过**：在「安全调用无需审查」开启时，若整条回复的调用都是只读工具，或目标全部在工作区可写范围内的 `write`/`edit`/`apply_patch`（不含删除）/`str_replace_editor`（非 `view` 写入），则跳过审查直接执行；删除补丁、带 `sandbox_permissions`、远端 SSH 写入、参数无法解析和其他工具仍需审查。
- **整批执行或整批不执行**：只要一个调用被拒，整批都不执行；被拒调用返回 `AUTO_REVIEW_DENIED`，同批其余调用返回 `AUTO_REVIEW_STOPPED`。
- **失败时询问一次**：审查模型不可用、连接异常或输出不合法时，临时故障先按提供方的重试策略重试；输出不合法时先纠错重试一次（无效回答只重试一次），仍失败时整批只询问一次；用户拒绝返回 `AUTO_REVIEW_USER_REJECTED`，无人可问返回 `AUTO_REVIEW_FAILED`。
- **压缩后保留可信指令**：主会话压缩时，审查模型会把可信用户指令摘要为 `plugin:auto-review/compaction` 记录，后续审查将其作为固定可信前缀保留。
- **严格策略**：审查模型 id 包含 `deepseek`（忽略大小写）时使用更严格的安全判断规则。
- **安全兜底**：插件未加载或运行时停用时，选择 Auto 的会话调用会以 `AUTO_PRESET_UNAVAILABLE` 拒绝，绝不以未审查的完全访问执行。

在插件页面的配置中可以关闭「安全调用无需审查」（`safeCalls=false`）以审查每一条含工具调用的回复。
)MD";

constexpr const char* kAutoReviewDetailEn = R"MD(## Overview

Enabling this plugin adds the **Auto** access mode to the session permission selector (shown as "Auto" on the plugin page):

- **One review per response**: all tool calls of an assistant response share one decision; `run_code` is reviewed as one call with its program and covers the inner `tools.*` calls.
- **Safe calls skip review**: with "Allow safe calls without review" on, a response runs without review when every call is read-only, or its targets are `write`/`edit`/`apply_patch` (without deletions)/`str_replace_editor` (non-`view` writes) inside the workspace-write range; deletion patches, `sandbox_permissions`, remote SSH writes, unparseable arguments and other tools are still reviewed.
- **All or nothing**: if the reviewer denies any call, none run; denied calls return `AUTO_REVIEW_DENIED`, the others return `AUTO_REVIEW_STOPPED`.
- **Ask once on failure**: transient reviewer failures are first retried under the provider's retry policy; an invalid answer is retried once with correction (only one invalid-answer retry); if it still fails, the response is asked about once; a user rejection returns `AUTO_REVIEW_USER_REJECTED`, and with nobody to ask `AUTO_REVIEW_FAILED`.
- **Trusted instructions survive compaction**: when the main session compacts, the reviewer summarizes trusted user instructions into a `plugin:auto-review/compaction` record and keeps that summary as a fixed trusted prefix for later reviews.
- **Strict rules**: review models whose id contains `deepseek` (case-insensitive) use strict judging rules.
- **Safety fallback**: without the loaded integration, calls of an Auto session are refused with `AUTO_PRESET_UNAVAILABLE` rather than running unreviewed with Full access.

Turn off "Allow safe calls without review" (`safeCalls=false`) in the plugin settings to review every response with tool calls.
)MD";

}  // namespace

void registerAutoReviewPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "auto-review";
  m.package_name = "@deepseek-ai/dsh-experimental-auto-review";
  m.name_zh = "自动";
  m.name_en = "Auto";
  m.desc_zh = "无沙箱运行，操作执行前由模型自动判断是否危险。";
  m.desc_en = "Automatically judge whether the agent’s actions are dangerous before they run, without a sandbox.";
  m.detail_zh = kAutoReviewDetailZh;
  m.detail_en = kAutoReviewDetailEn;
  m.icon = "shield";
  m.experimental = true;
  m.listed_by_default = true;
  m.default_enabled = false;
  m.config_schema = {
      {"safeCalls", "安全调用无需审查", "Allow safe calls without review",
       "当一次回复中的所有调用都是安全调用时跳过审查，例如读取文件，或编辑工作区写入权限允许的文件。",
       "Skip the review when every call in a response is safe, such as reading files or editing files that workspace write access allows.",
       ConfigFieldKind::Bool, true, 0, 0, {}},
  };
  m.declared_components = {
      {"hook", "auto-review", "Automatic LLM tool risk classifier", true, true, "自动 LLM 工具风险批审查钩子"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<AutoReviewPlugin>(); });
}

}  // namespace dsh::plugin
