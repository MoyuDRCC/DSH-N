#include "agent/multi/async_agents.h"

#include "agent/subagent_events.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <unordered_set>

namespace dsh::agent {

namespace {

constexpr std::string_view kEmptyFinalReply = "(subagent completed with empty text output)";
std::atomic<int> g_live_async_registries{0};

// 上游 continuation-messages.ts：按结算原因生成父会话可读的一句话状态
std::string settlementSummaryLine(std::string_view child_name, std::string_view stop_reason) {
  const std::string subject = "Background subagent " + std::string(child_name);
  if (stop_reason == "completed") return subject + " finished and will do no further work unless you send it more.";
  if (stop_reason == "aborted") return subject + " was stopped before it finished.";
  if (stop_reason == "max-tokens") return subject + " ran out of room before it finished.";
  if (stop_reason == "refusal") return subject + " declined the task.";
  if (stop_reason == "error") return subject + " failed before it finished.";
  return subject + " ended abnormally (" + std::string(stop_reason) + ") before it finished.";
}

// 将 AgentLoop 的错误结果归类为上游 stopReason 枚举（无法精确判定时归入 error）
std::string classifyStopReason(const Result<void>& res) {
  if (res) return "completed";
  const Error& err = res.error();
  auto icontains = [](std::string_view hay, std::string_view needle) {
    std::string h(hay), n(needle);
    for (auto& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (auto& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return h.find(n) != std::string::npos;
  };
  if (err.domain == ErrorDomain::Cancelled || icontains(err.code, "cancel") || icontains(err.code, "abort") ||
      icontains(err.code, "interrupt")) {
    return "aborted";
  }
  if (icontains(err.code, "refus") || icontains(err.code, "declined")) return "refusal";
  if (icontains(err.code, "max-token") || icontains(err.code, "max_token") || icontains(err.code, "maxtoken") ||
      icontains(err.code, "token_limit") || icontains(err.code, "max_output")) {
    return "max-tokens";
  }
  return "error";
}

// 对齐上游 lifecycle.ts epochStopReason：终止原因以本轮自己账本的最后一条 turn/end.reason 为准；
// reason.error.code 只在该 kind 为 error 时用于识别拒绝/配额等细分。
std::string resolveStopReason(const std::shared_ptr<AgentLoop>& loop, const Result<void>& res,
                              compat::SessionSeq after_seq, size_t fallback_index) {
  std::string kind;
  std::string error_code;
  if (loop) {
    loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      // 事件列表可能被 SurfaceReplace 剪枝删掉前缀，下标会失效；改用本轮开始前的 seq 水位过滤。
      bool any_seq = false;
      for (const auto& e : evs) {
        if (e.seq != 0) { any_seq = true; break; }
      }
      for (size_t i = 0; i < evs.size(); ++i) {
        const auto& ev = evs[i];
        if (any_seq ? (ev.seq != 0 && ev.seq <= after_seq) : i < fallback_index) continue;
        if (ev.type != "turn/end" || !ev.data.is_object() || !ev.data.contains("reason") ||
            !ev.data["reason"].is_object()) {
          continue;
        }
        const auto& reason = ev.data["reason"];
        if (reason.contains("kind") && reason["kind"].is_string()) {
          kind = reason["kind"].get<std::string>();
          error_code.clear();
          if (kind == "error" && reason.contains("error") && reason["error"].is_object()) {
            error_code = reason["error"].value("code", std::string{});
          }
        }
      }
    });
  }
  if (kind == "max-tokens") return "max-tokens";
  if (kind == "aborted" || kind == "interrupted") return "aborted";
  if (kind == "blocked") return "refusal";
  if (kind == "error") {
    if (!error_code.empty()) {
      Result<void> synthetic = Error::make(ErrorDomain::Llm, error_code, error_code);
      const std::string refined = classifyStopReason(synthetic);
      if (refined != "completed") return refined;
    }
    return "error";
  }
  if (kind == "completed") {
    // 记录为完成但本轮实际返回错误（如工具/落盘失败）时，失败优先
    return res ? "completed" : classifyStopReason(res);
  }
  if (!kind.empty()) return "error";
  return classifyStopReason(res);
}

// 从子会话持久化日志重建冷恢复选项：优先子会话 header + model/selection + descriptor，不沿用父会话当前模型选择
AgentOptions buildColdChildOptions(SessionManager& sm, std::string_view child_id, const AgentLoop& fallback) {
  const AgentOptions fb = fallback.options();
  AgentOptions opts;
  // 非策略运行时管线字段沿用调用方；策略状态（模型/权限/沙箱/Plan/预设）只从子会话日志重建
  opts.world = fb.world;
  opts.world_resolver = fb.world_resolver;
  opts.ui_locale = fb.ui_locale;
  opts.max_steps_per_turn = fb.max_steps_per_turn;
  opts.session_log_upload_enabled = fb.session_log_upload_enabled;
  opts.disable_progress_updates = fb.disable_progress_updates;
  opts.context_gov = fb.context_gov;
  std::string preset;
  bool saw_model = false;
  bool saw_role = false;
  const auto hdr = sm.findKnownHeader(child_id);
  if (hdr.has_value()) {
    if (hdr->cwd.has_value() && !hdr->cwd->empty()) opts.workspace_root = *hdr->cwd;
    if (hdr->agent_preset.has_value() && !hdr->agent_preset->empty()) preset = *hdr->agent_preset;
  }
  const auto evs = sm.readKnownSessionEvents(child_id);
  for (const auto& ev : evs) {
    if (!ev.data.is_object()) continue;
    if (ev.type == "subagent/descriptor") {
      const std::string label = ev.data.value("label", std::string{});
      if (!label.empty()) {
        opts.subagent_role = label;
        saw_role = true;
      }
    } else if (ev.type == "agent-preset/selected") {
      const std::string p = ev.data.value("agentPreset", std::string{});
      if (!p.empty()) preset = p;
    } else if (ev.type == "model/selection") {
      const std::string prov = ev.data.value("provider", std::string{});
      const std::string model = ev.data.value("model", std::string{});
      if (!prov.empty() && !model.empty()) {
        if (!saw_model) opts.selection = fb.selection;
        opts.selection.provider = prov;
        opts.selection.model = model;
        if (ev.data.contains("reasoningEffort") && ev.data["reasoningEffort"].is_string()) {
          opts.selection.reasoning_effort = ev.data["reasoningEffort"].get<std::string>();
        } else if (ev.data.contains("reasoningEffort") && ev.data["reasoningEffort"].is_null()) {
          opts.selection.reasoning_effort.clear();
        } else {
          opts.selection.reasoning_effort = "off";
        }
        if (ev.data.contains("maxTokens") && ev.data["maxTokens"].is_number_integer()) {
          opts.selection.max_tokens = ev.data["maxTokens"].get<int>();
        }
        if (ev.data.contains("temperature") && ev.data["temperature"].is_number()) {
          opts.selection.temperature = ev.data["temperature"].get<double>();
        }
        saw_model = true;
      }
    } else if (ev.type == "permission/preset") {
      const std::string p = ev.data.value("preset", std::string{});
      if (p == "read-only") {
        opts.permission_preset = p;
        opts.sandbox_mode = SandboxMode::ReadOnly;
      } else if (p == "workspace-write") {
        opts.permission_preset = p;
        opts.sandbox_mode = SandboxMode::WorkspaceWrite;
      } else if (p == "danger-full-access") {
        opts.permission_preset = p;
        opts.sandbox_mode = SandboxMode::DangerFullAccess;
      } else if (p == "auto") {
        opts.permission_preset = p;
      }
    } else if (ev.type == "sandbox/mode") {
      const std::string m = ev.data.value("mode", std::string{});
      if (m == "read-only") opts.sandbox_mode = SandboxMode::ReadOnly;
      else if (m == "workspace-write") opts.sandbox_mode = SandboxMode::WorkspaceWrite;
      else if (m == "danger-full-access") opts.sandbox_mode = SandboxMode::DangerFullAccess;
    } else if (ev.type == "plan/mode" && ev.data.contains("active") && ev.data["active"].is_boolean()) {
      opts.plan_mode = ev.data["active"].get<bool>();
    }
  }
  if (!saw_model) opts.selection = fb.selection;
  opts.preset = !preset.empty() ? preset : fb.preset;
  if (opts.workspace_root.empty()) opts.workspace_root = fb.workspace_root;
  if (!saw_role) opts.subagent_role = fb.subagent_role;
  opts.system_prompt.clear();
  // 委派子代理永远固定非交互审批边界
  opts.approval_policy = "never";
  opts.pin_approval_never = true;
  opts.interaction_gate = nullptr;
  return opts;
}

}  // namespace

AsyncAgentRegistry::AsyncAgentRegistry(std::weak_ptr<SessionManager> session_mgr)
    : smgr_(std::move(session_mgr)) {
  g_live_async_registries.fetch_add(1, std::memory_order_relaxed);
}

AsyncAgentRegistry::~AsyncAgentRegistry() {
  shutdownAll();
  g_live_async_registries.fetch_sub(1, std::memory_order_relaxed);
}

bool AsyncAgentRegistry::unifiedRuntimeActive() {
  return g_live_async_registries.load(std::memory_order_relaxed) > 0;
}

void AsyncAgentRegistry::bindSessionManager(std::weak_ptr<SessionManager> session_mgr) {
  std::scoped_lock lk(mu_);
  smgr_ = std::move(session_mgr);
}

void AsyncAgentRegistry::shutdownAll() {
  std::vector<std::thread> workers;
  std::vector<std::shared_ptr<AgentLoop>> loops_to_cancel;
  {
    std::scoped_lock lk(mu_);
    shutting_down_ = true;
    workers.reserve(slots_.size());
    for (auto& [_, s] : slots_) {
      if (s->running) {
        s->cancel_pending = true;
        s->run_stop_src.request_stop();
        if (s->loop) loops_to_cancel.push_back(s->loop);
      }
      if (s->worker.joinable()) {
        workers.push_back(std::move(s->worker));
      }
    }
  }
  for (auto& lp : loops_to_cancel) {
    lp->cancel({AgentCancelCause::Kind::Disposed, "registry shutdown"});
  }
  cv_.notify_all();
  for (auto& w : workers) {
    if (w.joinable()) {
      if (w.get_id() == std::this_thread::get_id()) w.detach();
      else w.join();
    }
  }
  const auto self_tid = std::this_thread::get_id();
  std::unique_lock lk(mu_);
  cv_.wait(lk, [&]() {
    for (const auto& [_, s] : slots_) {
      if (s->running && s->runner_tid != self_tid) return false;
    }
    return true;
  });
}

bool AsyncAgentRegistry::isSiblingNameTakenLocked(std::string_view parent_session_id,
                                                  std::string_view name) const {
  for (const auto& [_, s] : slots_) {
    if (s->parent_session_id == parent_session_id && s->name == name) return true;
  }
  if (auto it = reserved_names_.find(std::string(parent_session_id)); it != reserved_names_.end()) {
    if (it->second.contains(std::string(name))) return true;
  }
  return false;
}

void AsyncAgentRegistry::releaseReservedMemberNameLocked(std::string_view parent_session_id,
                                                         std::string_view name) {
  auto it = reserved_names_.find(std::string(parent_session_id));
  if (it == reserved_names_.end()) return;
  it->second.erase(std::string(name));
  if (it->second.empty()) reserved_names_.erase(it);
}

bool AsyncAgentRegistry::hasSiblingName(std::string_view parent_session_id, std::string_view name) const {
  if (name.empty()) return false;
  hydrateSubagentTreeFromLogs(parent_session_id);
  std::scoped_lock lk(mu_);
  return isSiblingNameTakenLocked(parent_session_id, name);
}

Result<std::string> AsyncAgentRegistry::reserveUniqueMemberName(std::string_view parent_session_id,
                                                                std::string_view preferred_name) {
  if (!parent_session_id.empty()) {
    hydrateSubagentTreeFromLogs(parent_session_id);
  }
  std::scoped_lock lk(mu_);
  const std::string pkey(parent_session_id);
  if (!preferred_name.empty()) {
    if (isSiblingNameTakenLocked(parent_session_id, preferred_name)) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_NAME_CONFLICT",
                         "A child subagent named '" + std::string(preferred_name) +
                             "' already exists in this session");
    }
    reserved_names_[pkey].insert(std::string(preferred_name));
    return std::string(preferred_name);
  }
  for (uint64_t ord = 1;; ++ord) {
    std::string cand = "agent-" + std::to_string(ord);
    if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
      reserved_names_[pkey].insert(cand);
      return cand;
    }
  }
}

void AsyncAgentRegistry::releaseReservedMemberName(std::string_view parent_session_id,
                                                   std::string_view name) {
  if (name.empty()) return;
  std::scoped_lock lk(mu_);
  releaseReservedMemberNameLocked(parent_session_id, name);
}

size_t AsyncAgentRegistry::countRunningInTreeLocked(std::string_view root_session_id) const {
  if (root_session_id.empty()) {
    size_t running = 0;
    for (const auto& [_, s] : slots_) {
      if (s->running) ++running;
    }
    return running;
  }
  std::unordered_set<std::string> tree_parents{std::string(root_session_id)};
  bool progressed = true;
  while (progressed) {
    progressed = false;
    for (const auto& [_, s] : slots_) {
      if (!s->child_session_id.empty() && tree_parents.contains(s->parent_session_id) &&
          !tree_parents.contains(s->child_session_id)) {
        tree_parents.insert(s->child_session_id);
        progressed = true;
      }
    }
  }
  size_t running = 0;
  for (const auto& [_, s] : slots_) {
    if (s->running && tree_parents.contains(s->parent_session_id)) {
      ++running;
    }
  }
  return running;
}

int AsyncAgentRegistry::countDirectRunningChildrenLocked(std::string_view parent_session_id) const {
  int running = 0;
  for (const auto& [_, s] : slots_) {
    if (s->running && s->parent_session_id == parent_session_id) ++running;
  }
  return running;
}

void AsyncAgentRegistry::releaseActiveSlotLocked(std::string_view root_session_id) {
  auto it = reserved_active_.find(std::string(root_session_id));
  if (it == reserved_active_.end()) return;
  if (it->second <= 1) reserved_active_.erase(it);
  else --it->second;
}

size_t AsyncAgentRegistry::countActiveInTree(std::string_view root_session_id) const {
  if (!root_session_id.empty()) {
    hydrateSubagentTreeFromLogs(root_session_id);
  }
  std::scoped_lock lk(mu_);
  size_t count = countRunningInTreeLocked(root_session_id);
  if (auto it = reserved_active_.find(std::string(root_session_id)); it != reserved_active_.end()) {
    count += it->second;
  }
  return count;
}

bool AsyncAgentRegistry::tryAcquireActiveSlot(std::string_view root_session_id, size_t max_active) {
  if (!root_session_id.empty()) {
    hydrateSubagentTreeFromLogs(root_session_id);
  }
  std::scoped_lock lk(mu_);
  const size_t running = countRunningInTreeLocked(root_session_id);
  const std::string key(root_session_id);
  const size_t reserved = reserved_active_[key];
  if (running + reserved >= max_active) return false;
  reserved_active_[key] = reserved + 1;
  return true;
}

void AsyncAgentRegistry::releaseActiveSlot(std::string_view root_session_id) {
  std::scoped_lock lk(mu_);
  releaseActiveSlotLocked(root_session_id);
}

// 从持久化会话日志按需水合历史 subagent/spawn 后代树，确保重启后仍可按名称发现、分配与恢复追问
void AsyncAgentRegistry::hydrateSubagentTreeFromLogs(std::string_view root_or_parent_id) const {
  if (root_or_parent_id.empty()) return;
  std::shared_ptr<SessionManager> sm;
  {
    std::scoped_lock lk(mu_);
    sm = smgr_.lock();
  }
  if (!sm) return;

  std::string start_id = sm->resolveRootSessionId(root_or_parent_id);
  if (start_id.empty()) start_id = std::string(root_or_parent_id);

  struct DiscoveredChild {
    std::string parent_id;
    std::string child_id;
    std::string name;
    std::string role;
    std::string mode = "continuable";
    std::string diagnostic;
    bool forked = false;
    bool failed = false;
    std::string summary;
  };
  std::vector<DiscoveredChild> discovered;
  std::unordered_map<std::string, size_t> child_pos;
  std::unordered_set<std::string> visited;
  std::deque<std::string> queue{start_id};
  auto classify_read_error = [](const Error& err) {
    const std::string code = [&]() {
      std::string c = err.code;
      for (auto& ch : c) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
      return c;
    }();
    if (err.domain == ErrorDomain::Format || code.find("CORRUPT") != std::string::npos ||
        code.find("NON_CONTIGUOUS") != std::string::npos || code.find("UNKNOWN_REQUIRED_EVENT") != std::string::npos ||
        code.find("SOURCE_CONFLICT") != std::string::npos || code.find("EMPTY_LOG") != std::string::npos) {
      return std::string("corrupt");
    }
    return std::string("unavailable");
  };
  auto known_mode = [](std::string_view m) {
    return m == "continuable" || m == "one-shot" || m == "external" || m == "unknown";
  };

  while (!queue.empty() && visited.size() < 64) {
    const std::string pid = std::move(queue.front());
    queue.pop_front();
    if (!visited.insert(pid).second) continue;

    auto read = sm->readKnownSessionEventsChecked(pid);
    if (!read) {
      if (pid == start_id) break;
      auto dit = child_pos.find(pid);
      if (dit != child_pos.end()) {
        auto& child = discovered[dit->second];
        if (child.diagnostic.empty()) child.diagnostic = classify_read_error(read.error());
      }
      continue;
    }
    const auto& evs = read.value();
    if (pid != start_id) {
      auto dit = child_pos.find(pid);
      if (dit != child_pos.end()) {
        auto& child = discovered[dit->second];
        // 未知版本/形态的目录项：仍尝试读取其子目录，但自身作为 unsupported 诊断行保留
        if (child.mode == "unknown" && child.diagnostic.empty()) child.diagnostic = "unsupported";
      }
    }
    std::unordered_map<std::string, size_t> child_idx;
    // fork 种子会复制父会话的 subagent/catalog，只采纳最后一个继承标记之后的自身目录事实
    size_t own_start = 0;
    for (size_t i = 0; i < evs.size(); ++i) {
      if (evs[i].type == "session/end-seed" && evs[i].data.is_object() &&
          evs[i].data.value("inherited", false)) {
        own_start = i + 1;
      }
    }
    for (size_t i = own_start; i < evs.size(); ++i) {
      const auto& ev = evs[i];
      if (!ev.data.is_object()) continue;
      if (ev.type == "subagent/catalog" || ev.type == "subagent/spawn") {
        const std::string cid = ev.data.value("childId", ev.data.value("childSessionId", std::string{}));
        if (cid.empty()) continue;
        if (child_pos.contains(cid)) continue;
        std::string mode = "continuable";
        std::string pre_diagnostic;
        if (ev.type == "subagent/catalog") {
          if (!ev.data.contains("mode") || !ev.data["mode"].is_string()) {
            mode = "corrupt";
            pre_diagnostic = "corrupt";
          } else {
            mode = ev.data["mode"].get<std::string>();
            if (!known_mode(mode)) {
              mode = "unknown";
            }
          }
        } else {
          // 兼容历史 subagent/spawn：旧格式没有 mode 时按 continuable 处理
          const std::string legacy_mode = ev.data.value("mode", std::string("continuable"));
          mode = known_mode(legacy_mode) ? legacy_mode : "unknown";
        }
        DiscoveredChild dc;
        dc.parent_id = pid;
        dc.child_id = cid;
        dc.name = ev.data.value("name", std::string{});
        dc.role = ev.data.value("label", ev.data.value("role", std::string{"Subagent"}));
        dc.mode = mode;
        dc.diagnostic = std::move(pre_diagnostic);
        dc.forked = (ev.data.value("agentType", std::string{}) == "fork") || cid.starts_with("fork-");
        const size_t idx = discovered.size();
        child_idx[cid] = idx;
        child_pos[cid] = idx;
        discovered.push_back(std::move(dc));
        // external 不拥有本地会话，不尝试读日志；corrupt 项已经带诊断不继续下钻
        if (discovered[idx].diagnostic.empty() && discovered[idx].mode != "external") queue.push_back(cid);
      } else if (ev.type == "subagent/end") {
        const std::string cid = ev.data.value("childSessionId", std::string{});
        if (auto it = child_idx.find(cid); it != child_idx.end()) {
          discovered[it->second].failed = ev.data.value("isError", false);
          discovered[it->second].summary = ev.data.value("summary", std::string{});
        }
      } else if (ev.type == "user/message" && ev.data.contains("source") && ev.data["source"].is_object()) {
        const auto& src = ev.data["source"];
        const std::string sk = src.value("kind", std::string{});
        if (sk == "subagent-settled" || sk == "subagent-notification") {
          const std::string cid = src.value("senderSessionId", std::string{});
          if (auto it = child_idx.find(cid); it != child_idx.end()) {
            discovered[it->second].failed = (src.value("stopReason", std::string("completed")) != "completed");
            discovered[it->second].summary = src.value("summary", std::string{});
          }
        }
      }
    }
  }
  if (discovered.empty()) return;

  std::scoped_lock lk(mu_);
  for (auto& dc : discovered) {
    std::shared_ptr<AgentSlot> existing;
    for (const auto& [_, s] : slots_) {
      if (s->child_session_id == dc.child_id) {
        existing = s;
        break;
      }
    }
    if (existing) {
      // 既有内存槽位可能先于日志水合创建；补上迟到的诊断事实
      if (existing->diagnostic.empty() && !dc.diagnostic.empty()) {
        existing->diagnostic = dc.diagnostic;
        if (existing->mode.empty() || existing->mode == "continuable") existing->mode = dc.mode;
      }
      continue;
    }
    auto slot = std::make_shared<AgentSlot>();
    const uint64_t seq = next_seq_++;
    slot->agent_id = "agent_" + std::to_string(seq);
    const bool hidden_or_diag = dc.mode != "continuable" || !dc.diagnostic.empty();
    slot->name = dc.name.empty() ? (hidden_or_diag ? dc.child_id : ("agent-" + std::to_string(seq))) : std::move(dc.name);
    slot->child_session_id = std::move(dc.child_id);
    slot->parent_session_id = std::move(dc.parent_id);
    slot->role = std::move(dc.role);
    slot->mode = std::move(dc.mode);
    slot->diagnostic = std::move(dc.diagnostic);
    slot->forked = dc.forked;
    slot->failed = dc.failed;
    slot->completed_turns = 1;
    if (dc.failed) slot->last_error = std::move(dc.summary);
    else slot->last_reply = std::move(dc.summary);
    slots_[slot->agent_id] = std::move(slot);
  }
}

std::string AsyncAgentRegistry::extractLastAssistantReply(const std::shared_ptr<AgentLoop>& loop) {
  if (!loop) return {};
  const auto msgs = loop->deriveMessagesSnapshot();
  for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
    if (it->role == llm::Message::Role::Assistant) {
      std::string reply;
      for (const auto& blk : it->content) {
        if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
          if (!reply.empty()) reply.push_back('\n');
          reply += blk.text;
        }
      }
      if (!reply.empty()) return reply;
    }
  }
  return "(subagent completed with empty text output)";
}

std::string AsyncAgentRegistry::computeFullPathLocked(std::string_view root_session_id,
                                                      const AgentSlot& slot) const {
  std::vector<std::string> segs;
  const AgentSlot* cur = &slot;
  for (int guard = 0; guard < 32 && cur != nullptr; ++guard) {
    segs.push_back(cur->name.empty() ? cur->agent_id : cur->name);
    if (root_session_id.empty() || cur->parent_session_id == root_session_id) break;
    const AgentSlot* parent_slot = nullptr;
    for (const auto& [_, cand] : slots_) {
      if (!cand->child_session_id.empty() && cand->child_session_id == cur->parent_session_id) {
        parent_slot = cand.get();
        break;
      }
    }
    if (!parent_slot) break;
    cur = parent_slot;
  }
  std::reverse(segs.begin(), segs.end());
  std::string joined;
  for (size_t i = 0; i < segs.size(); ++i) {
    if (i > 0) joined.push_back('/');
    joined += segs[i];
  }
  return joined;
}

ManagedAgentView AsyncAgentRegistry::toViewLocked(const AgentSlot& s,
                                                  std::string_view root_session_id) const {
  return ManagedAgentView{
      s.agent_id,
      s.name,
      computeFullPathLocked(root_session_id, s),
      s.child_session_id,
      s.parent_session_id,
      s.role,
      s.forked,
      s.running,
      s.failed,
      s.completed_turns,
      s.last_reply,
      s.last_error,
      s.mode,
      s.diagnostic,
      s.external ? s.external_provider : std::string{},
  };
}

std::shared_ptr<AsyncAgentRegistry::AgentSlot> AsyncAgentRegistry::findSlotFlexibleLocked(
    std::string_view token) const {
  if (token.empty()) return nullptr;
  if (auto it = slots_.find(std::string(token)); it != slots_.end()) {
    return it->second;
  }
  for (const auto& [_, s] : slots_) {
    if (s->name == token || (!s->child_session_id.empty() && s->child_session_id == token)) {
      return s;
    }
  }
  for (const auto& [_, s] : slots_) {
    if (computeFullPathLocked({}, *s) == token) {
      return s;
    }
  }
  return nullptr;
}

std::string AsyncAgentRegistry::launchWorkerLocked(const std::shared_ptr<AgentSlot>& slot,
                                                   std::weak_ptr<AgentLoop> parent_loop,
                                                   std::string prompt,
                                                   bool emit_spawn_end,
                                                   std::string sender_name,
                                                   std::string sender_session_id,
                                                   bool agent_message,
                                                   InboxTarget target,
                                                   bool include_delivery_guidance) {
  if (!slot || !slot->loop) return {};
  std::shared_ptr<AgentLoop> child_loop = slot->loop;
  const InboxTarget effective_target = slot->running ? InboxTarget::Steering : target;
  std::string text;
  nlohmann::json source;
  if (agent_message) {
    text = "Agent " + sender_name + " sent a message: " + prompt;
    source = {{"kind", "agent-message"}, {"form", "relay"}, {"senderSessionId", sender_session_id}};
  } else {
    text = std::move(prompt);
    source = effective_target == InboxTarget::Steering ? nlohmann::json{{"kind", "steering"}}
                                                       : nlohmann::json{{"kind", "user"}};
  }
  if (include_delivery_guidance) {
    text += "\n\nYour final answer is delivered automatically if your parent is still online. Include the result "
            "and relevant evidence in that answer; the parent does not receive your full transcript, tool output, or "
            "reasoning. If your last action is a message to your parent, the completion notice omits your final answer; "
            "include the result and relevant evidence in that message.";
  }
  if (slot->running) {
    // 运行中的子代理：插入下一步队列等待当前步/轮次边界消费，不另起 worker
    slot->omit_closing_text = false;
    return child_loop->enqueueMessageWithSource(std::move(text), std::move(source), InboxTarget::Steering);
  }
  // 先占位 running=true 并建立独立轮次取消源，再解锁回收旧工作线程，防止无锁窗口内并发派发或丢失取消信号
  slot->running = true;
  slot->cancel_pending = shutting_down_;
  slot->omit_closing_text = false;
  slot->run_stop_src = std::stop_source{};
  if (shutting_down_) slot->run_stop_src.request_stop();
  slot->runner_tid = {};
  slot->failed = false;
  slot->last_error.clear();
  slot->run_id = "run_" + std::to_string(next_seq_++);
  const std::string run_id = slot->run_id;
  if (slot->worker.joinable()) {
    std::thread old_worker = std::move(slot->worker);
    struct ScopedUnlock {
      std::mutex& m;
      explicit ScopedUnlock(std::mutex& mu) : m(mu) { m.unlock(); }
      ~ScopedUnlock() { m.lock(); }
    } unlock_guard(mu_);
    if (old_worker.get_id() == std::this_thread::get_id()) {
      old_worker.detach();
    } else {
      old_worker.join();
    }
  }
  std::stop_token run_tok = slot->run_stop_src.get_token();
  const std::string message_id = child_loop->enqueueMessageWithSource(std::move(text), std::move(source), effective_target);

  slot->worker = std::thread([this, slot, child_loop, parent_loop, emit_spawn_end, run_id, run_tok = std::move(run_tok)]() mutable {
    bool pre_cancelled = false;
    std::shared_ptr<EventBus> bus;
    int start_running_children = 0;
    uint64_t start_seq = 0;
    {
      std::scoped_lock lk(mu_);
      slot->runner_tid = std::this_thread::get_id();
      pre_cancelled = slot->cancel_pending || run_tok.stop_requested();
      if (auto sm = smgr_.lock()) bus = sm->eventBus();
      start_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
      start_seq = ++lifecycle_seq_;
      if (bus) {
        SubagentLifecycleNotice ev;
        ev.start = true;
        ev.seq = start_seq;
        ev.run_id = run_id;
        ev.provider = slot->forked ? "fork" : "spawn";
        ev.parent_session_id = slot->parent_session_id;
        ev.id = slot->child_session_id;
        ev.running_children = start_running_children;
        lifecycle_outbox_.push_back({std::move(ev), bus});
      }
    }
    drainLifecycleEvents();
    // 记录本轮开始前的事件数：stopReason 只看本轮自己新增的最后一条 turn/end
    size_t events_before_run = 0;
    compat::SessionSeq events_before_seq = 0;
    child_loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      events_before_run = evs.size();
      for (const auto& ev : evs) events_before_seq = std::max(events_before_seq, ev.seq);
    });
    Result<void> res = pre_cancelled
                           ? Result<void>(Error::make(ErrorDomain::Cancelled, "CANCELLED",
                                                      "interrupted by parent agent"))
                           : child_loop->runPendingTurns(run_tok);
    // AgentLoop 可能在外部 stop 的入口/轮间直接成功返回；取消必须结算为 aborted，不能冒充 completed。
    if (res && run_tok.stop_requested()) {
      res = Result<void>(Error::make(ErrorDomain::Cancelled, "CANCELLED", "interrupted by parent agent"));
    }
    const std::string stop_reason = resolveStopReason(child_loop, res, events_before_seq, events_before_run);
    const bool is_err = stop_reason != "completed";
    std::string err_msg;
    if (!res) err_msg = res.error().message;
    const std::string summary = extractLastAssistantReply(child_loop);
    std::string notice;
    std::string display_id;
    std::shared_ptr<SessionManager> sm;
    bool shutting = false;
    bool omit_closing = false;
    int end_running_children = 0;
    uint64_t end_seq = 0;
    {
      std::scoped_lock lk(mu_);
      shutting = shutting_down_;
      sm = smgr_.lock();
      if (sm && !slot->parent_session_id.empty()) {
        const std::string root_id = sm->resolveRootSessionId(slot->parent_session_id);
        display_id = computeFullPathLocked(root_id, *slot);
      }
      if (display_id.empty()) display_id = slot->name.empty() ? slot->agent_id : slot->name;
      slot->running = false;
      slot->cancel_pending = false;
      slot->runner_tid = {};
      omit_closing = slot->omit_closing_text;
      if (omit_closing && child_loop) {
        // 上游：只有“刚给直接父代理发消息”才是最后动作；之后任何顶层 tool/call，
        // 或 PTC 内发出的下一条 tool/ptc-dispatch-start，都让 closing text 重新附带。
        // 嵌套 send_message 自己的 tool/ptc-dispatch 完成事件不算“之后还有工具调用”。
        child_loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          for (const auto& ev : evs) {
            if (ev.seq > slot->omit_mark_seq &&
                (ev.type == "tool/call" || ev.type == "tool/ptc-dispatch-start")) {
              omit_closing = false;
              break;
            }
          }
        });
      }
      if (is_err) {
        slot->failed = true;
        slot->last_error = err_msg;
      } else {
        ++slot->completed_turns;
        slot->last_reply = summary;
      }
      // 释放本地激活引用：槽位从此仅保留持久化子会话记录，后续消息走冷恢复路径
      slot->loop.reset();
      cv_.notify_all();
      const std::string line = settlementSummaryLine(display_id, stop_reason);
      notice = line;
      const std::string closing = (summary == kEmptyFinalReply) ? std::string{} : summary;
      if (!omit_closing) {
        if (closing.empty()) notice += "\n\nIt left no closing message.";
        else notice += "\n\nIts closing message:\n" + closing;
      } else {
        notice += "\n\nIt sent you a message just before finishing, so its closing message is omitted.";
      }
      if (is_err && !err_msg.empty()) notice += "\n\n" + err_msg;
    }
    if (!shutting) {
      // 通知始终投给直接父会话；sender 可能是兄弟/祖先，不能用 sender 的状态决定目标队列。
      std::shared_ptr<AgentLoop> p;
      if (sm && !slot->parent_session_id.empty()) {
        p = sm->findLiveSession(slot->parent_session_id);
        if (!p) {
          if (auto reattached = sm->attachSessionById(slot->parent_session_id)) {
            p = reattached.value();
          }
        }
      }
      if (!p) {
        auto cand = parent_loop.lock();
        if (cand && cand->sessionId() == slot->parent_session_id) p = std::move(cand);
      }
      (void)emit_spawn_end;
      // 对齐原版 @deepseek-ai/dsh-subagent/continuation-messages：结算统一通过 subagent-settled 通知父会话
      std::string src_stop_reason = stop_reason;
      std::string src_summary = settlementSummaryLine(display_id, stop_reason);
      nlohmann::json src_meta = {
          {"kind", "subagent-settled"},
          {"form", "notice"},
          {"senderSessionId", slot->child_session_id},
          {"stopReason", std::move(src_stop_reason)},
          {"summary", utf::truncateUtf8Safe(src_summary, 120, "…")},
      };
      const auto driver = sm ? sm->wakeupDriver() : nullptr;
      if (driver && !slot->parent_session_id.empty()) {
        const InboxTarget tgt =
            (p && p->status() == AgentStatus::Running) ? InboxTarget::Steering : InboxTarget::NextTurn;
        // 唤醒父会话前主动释放栈上强引用，防止父会话若刚被淘汰时在 LeaseFence 处自锁
        p.reset();
        (void)driver->wakeSession(slot->parent_session_id, std::move(notice), std::move(src_meta), tgt);
      } else if (p) {
        p->enqueueMessageWithSource(std::move(notice), std::move(src_meta), InboxTarget::Steering);
      }
    }
    // SessionManager 若仍独占持有该空闲子会话 loop，则在结算后、end 之前立即摘除，避免滞留到下一次 LRU 淘汰
    if (sm && !slot->child_session_id.empty()) {
      AgentLoop* settled_loop = child_loop.get();
      child_loop.reset();
      if (settled_loop) sm->releaseSettledSubagent(slot->child_session_id, settled_loop);
    }
    // observe-only：结算通知已投递、本地 loop 已释放后才分配 seq 并按序发 end，不写会话日志。
    {
      std::scoped_lock lk(mu_);
      if (bus) {
        end_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
        end_seq = ++lifecycle_seq_;
        SubagentLifecycleNotice ev;
        ev.start = false;
        ev.seq = end_seq;
        ev.run_id = run_id;
        ev.provider = slot->forked ? "fork" : "spawn";
        ev.parent_session_id = slot->parent_session_id;
        ev.id = slot->child_session_id;
        ev.stop_reason = stop_reason;
        ev.last_assistant_message = (summary == kEmptyFinalReply) ? std::string{} : summary;
        ev.running_children = end_running_children;
        lifecycle_outbox_.push_back({std::move(ev), bus});
      }
    }
    drainLifecycleEvents();
  });
  slot->runner_tid = slot->worker.get_id();
  return message_id;
}

void AsyncAgentRegistry::drainLifecycleEvents() {
  std::unique_lock<std::mutex> lk(mu_);
  if (draining_lifecycle_) return;
  draining_lifecycle_ = true;
  while (!lifecycle_outbox_.empty()) {
    PendingLifecycleEvent item = std::move(lifecycle_outbox_.front());
    lifecycle_outbox_.pop_front();
    lk.unlock();
    item.bus->publish(item.notice);
    lk.lock();
  }
  draining_lifecycle_ = false;
}

std::string AsyncAgentRegistry::startBackground(std::string parent_session_id,
                                                std::string role,
                                                bool forked,
                                                std::shared_ptr<AgentLoop> child_loop,
                                                std::weak_ptr<AgentLoop> parent_loop,
                                                std::string initial_prompt,
                                                std::string preferred_name,
                                                std::string spawn_call_id,
                                                std::string release_reserved_root_id) {
  // 上游 createAgentMessage：初始任务以父代理名义投递（root 为 lead，其余为成员完整路径名）
  std::string sender_name = "lead";
  if (auto sm = smgr_.lock(); sm && !parent_session_id.empty()) {
    const std::string root_id = sm->resolveRootSessionId(parent_session_id);
    if (!root_id.empty() && root_id != parent_session_id) sender_name = memberNameOf(root_id, parent_session_id);
  }
  std::scoped_lock lk(mu_);
  auto slot = std::make_shared<AgentSlot>();
  const uint64_t seq = next_seq_++;
  slot->agent_id = "agent_" + std::to_string(seq);
  if (preferred_name.empty()) {
    for (uint64_t ord = 1;; ++ord) {
      std::string cand = "agent-" + std::to_string(ord);
      if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
        slot->name = std::move(cand);
        break;
      }
    }
  } else {
    slot->name = std::move(preferred_name);
  }
  slot->child_session_id = child_loop ? child_loop->sessionId() : std::string{};
  slot->spawn_call_id = std::move(spawn_call_id);
  slot->parent_session_id = std::move(parent_session_id);
  slot->role = role.empty() ? "Subagent" : std::move(role);
  slot->forked = forked;
  slot->loop = std::move(child_loop);
  slots_[slot->agent_id] = slot;
  releaseReservedMemberNameLocked(slot->parent_session_id, slot->name);
  (void)launchWorkerLocked(slot, std::move(parent_loop), std::move(initial_prompt), true, std::move(sender_name),
                           slot->parent_session_id, /*agent_message=*/true, InboxTarget::NextTurn,
                           /*include_delivery_guidance=*/true);
  // 后台线程已标记 slot->running = true，原地释放预占名额，确保无空窗也无重复计数
  if (!release_reserved_root_id.empty()) {
    releaseActiveSlotLocked(release_reserved_root_id);
  }
  return slot->agent_id;
}

Result<ManagedAgentView> AsyncAgentRegistry::startExternal(
    std::string parent_session_id,
    std::string root_session_id,
    std::string role,
    std::string preferred_name,
    std::string provider,
    std::string prompt,
    std::string model,
    std::weak_ptr<AgentLoop> parent_loop,
    std::string workspace_root,
    std::filesystem::path dsh_home,
    std::string call_id,
    std::string release_reserved_root_id) {
  auto spec = ExternalSubagentProviderRegistry::instance().find(provider);
  if (!spec || !spec->run || spec->token == 0) {
    return Error::make(ErrorDomain::Tool, "EXTERNAL_PROVIDER_NOT_INSTALLED",
                       "External provider '" + provider + "' is not installed.");
  }
  auto sm = smgr_.lock();
  auto parent = parent_loop.lock();
  if (!sm || !parent) {
    return Error::make(ErrorDomain::Tool, "SUBAGENT_RUNTIME_UNAVAILABLE",
                       "External subagent runtime is unavailable.");
  }

  auto slot = std::make_shared<AgentSlot>();
  {
    std::scoped_lock lk(mu_);
    if (shutting_down_) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_SHUTTING_DOWN",
                         "External subagent runtime is shutting down.");
    }
    const uint64_t seq = next_seq_++;
    slot->agent_id = "agent_" + std::to_string(seq);
    if (!preferred_name.empty()) {
      slot->name = std::move(preferred_name);
    } else {
      for (uint64_t ord = 1;; ++ord) {
        std::string cand = "agent-" + std::to_string(ord);
        if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
          slot->name = std::move(cand);
          break;
        }
      }
    }
    slot->child_session_id = "external-" + spec->id + "-" + crypto::randomUuidV4();
    slot->parent_session_id = parent_session_id;
    slot->role = role.empty() ? "External Subagent" : std::move(role);
    slot->mode = "external";
    slot->external = true;
    slot->external_provider = spec->id;
    slot->spawn_call_id = std::move(call_id);
    slot->running = true;
    slot->cancel_pending = false;
    slot->run_stop_src = std::stop_source{};
    slot->run_id = "run_" + std::to_string(next_seq_++);
    // 在写父日志前先登记运行槽，目录发布失败时可回滚，且并发水合不会把进行中的 external 当历史副本。
    slots_[slot->agent_id] = slot;
  }
  const std::string external_id = slot->child_session_id;
  const std::string catalog_name = slot->name;
  const std::string label = slot->role;
  // 在真正提交（写 catalog 或启动线程）前再次核对 token；插件重载/停用后返回可重试失败且不写父日志。
  if (auto current = ExternalSubagentProviderRegistry::instance().find(provider);
      !current || current->token != spec->token || !current->run) {
    std::scoped_lock lk(mu_);
    slots_.erase(slot->agent_id);
    return Error::make(ErrorDomain::Tool, "EXTERNAL_PROVIDER_CHANGED",
                       "External provider '" + provider +
                           "' changed or was unloaded before the run committed; retry the subagent call.",
                       /*retry=*/true);
  }
  auto appended = parent->appendDomainEvent("subagent/catalog", {
      {"version", 3},
      {"childId", external_id},
      {"childCreatedAt", nowEpochMs()},
      {"name", catalog_name},
      {"mode", "external"},
      {"label", label},
  });
  if (!appended) {
    std::scoped_lock lk(mu_);
    slots_.erase(slot->agent_id);
    return Error::make(ErrorDomain::Io, "EXTERNAL_SUBAGENT_CATALOG_FAILED",
                       "Failed to record external subagent catalog entry: " + appended.error().message);
  }

  ExternalSubagentRunRequest req;
  req.prompt = std::move(prompt);
  req.description = label;
  req.provider = spec->id;
  req.model = std::move(model);
  req.session_id = parent_session_id;
  req.call_id = slot->spawn_call_id;
  req.workspace_root = std::move(workspace_root);
  req.dsh_home = std::move(dsh_home);
  const ExternalSubagentProvider runner = *spec;
  const std::string run_id = slot->run_id;
  const std::stop_token run_tok = slot->run_stop_src.get_token();
  auto record_failed_start = [&](std::string_view summary) {
    // 线程未创建时 catalog 已经落盘：补落一条 error 的 subagent/end，保证重启/水合后是已结算失败而非幽灵运行。
    (void)parent->appendDomainEvent("subagent/end", {
        {"childSessionId", external_id},
        {"isError", true},
        {"stopReason", "error"},
        {"summary", std::string(summary)},
    });
  };
  ManagedAgentView view;
  {
    std::unique_lock<std::mutex> lk(mu_);
    view = toViewLocked(*slot, root_session_id);
    bool gate_token_ok = false;
    bool thread_create_failed = false;
    try {
      gate_token_ok = ExternalSubagentProviderRegistry::instance().runStartGate(
          provider, spec->token, [&]() {
            slot->worker = std::thread([this, slot, runner, req, run_tok, run_id, parent_loop, root_session_id]() mutable {
        bool pre_cancelled = false;
        std::shared_ptr<EventBus> bus;
        int start_running_children = 0;
        uint64_t start_seq = 0;
        {
          std::scoped_lock lk(mu_);
          slot->runner_tid = std::this_thread::get_id();
          pre_cancelled = slot->cancel_pending || run_tok.stop_requested();
          if (auto s = smgr_.lock()) bus = s->eventBus();
          start_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
          start_seq = ++lifecycle_seq_;
          if (bus) {
            SubagentLifecycleNotice ev;
            ev.start = true;
            ev.seq = start_seq;
            ev.run_id = run_id;
            ev.provider = runner.id;
            ev.parent_session_id = slot->parent_session_id;
            ev.id = slot->child_session_id;
            ev.local = false;
            ev.running_children = start_running_children;
            lifecycle_outbox_.push_back({std::move(ev), bus});
          }
        }
        drainLifecycleEvents();
        ExternalSubagentRunResult out;
        if (pre_cancelled) {
          out.ok = false;
          out.stop_reason = "aborted";
          out.diagnostic = "External subagent was interrupted before it started.";
        } else {
          try {
            out = runner.run(req, run_tok);
          } catch (const std::exception& e) {
            out.ok = false;
            out.stop_reason = "error";
            out.diagnostic = std::string("External provider threw: ") + e.what();
          } catch (...) {
            out.ok = false;
            out.stop_reason = "error";
            out.diagnostic = "External provider threw an unknown exception.";
          }
        }
        std::string stop_reason = out.stop_reason.empty() ? (out.ok ? "completed" : "error") : out.stop_reason;
        if (stop_reason == "cancelled") stop_reason = "aborted";
        if (!out.ok && stop_reason == "completed") stop_reason = "error";
        if (run_tok.stop_requested() && stop_reason != "completed" && stop_reason != "max-tokens") {
          stop_reason = "aborted";
          if (out.diagnostic.empty()) out.diagnostic = "External subagent was interrupted by its parent.";
        }
        const bool is_err = !out.ok || stop_reason != "completed";
        if (out.output.empty() && out.ok) out.output = std::string(kEmptyFinalReply);
        const std::string summary = out.output;
        std::string notice;
        std::string display_id;
        std::shared_ptr<SessionManager> sm2;
        bool shutting = false;
        int end_running_children = 0;
        uint64_t end_seq = 0;
        {
          std::scoped_lock lk(mu_);
          shutting = shutting_down_;
          sm2 = smgr_.lock();
          display_id = computeFullPathLocked(root_session_id, *slot);
          if (display_id.empty()) display_id = slot->name.empty() ? slot->agent_id : slot->name;
          slot->running = false;
          slot->cancel_pending = false;
          slot->runner_tid = {};
          if (is_err) {
            slot->failed = true;
            slot->last_error = out.diagnostic;
          } else {
            ++slot->completed_turns;
            slot->last_reply = summary;
          }
          cv_.notify_all();
          notice = settlementSummaryLine(display_id, stop_reason);
          if (!summary.empty() && summary != kEmptyFinalReply) notice += "\n\nIts closing message:\n" + summary;
          if (is_err && !out.diagnostic.empty()) notice += "\n\n" + out.diagnostic;
        }
        if (!shutting && sm2 && !slot->parent_session_id.empty()) {
          std::shared_ptr<AgentLoop> p = sm2->findLiveSession(slot->parent_session_id);
          if (!p) {
            if (auto reattached = sm2->attachSessionById(slot->parent_session_id)) p = reattached.value();
          }
          if (!p) {
            if (auto cand = parent_loop.lock(); cand && cand->sessionId() == slot->parent_session_id) p = std::move(cand);
          }
          nlohmann::json src_meta = {
              {"kind", "subagent-settled"},
              {"form", "notice"},
              {"senderSessionId", slot->child_session_id},
              {"stopReason", stop_reason},
              {"summary", utf::truncateUtf8Safe(settlementSummaryLine(display_id, stop_reason), 120, "…")},
              {"provider", runner.id},
          };
          const auto driver = sm2->wakeupDriver();
          if (driver) {
            const InboxTarget tgt =
                (p && p->status() == AgentStatus::Running) ? InboxTarget::Steering : InboxTarget::NextTurn;
            p.reset();
            (void)driver->wakeSession(slot->parent_session_id, std::move(notice), std::move(src_meta), tgt);
          } else if (p) {
            p->enqueueMessageWithSource(std::move(notice), std::move(src_meta), InboxTarget::Steering);
          }
        }
        {
          std::scoped_lock lk(mu_);
          if (bus) {
            end_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
            end_seq = ++lifecycle_seq_;
            SubagentLifecycleNotice ev;
            ev.start = false;
            ev.seq = end_seq;
            ev.run_id = run_id;
            ev.provider = runner.id;
            ev.parent_session_id = slot->parent_session_id;
            ev.id = slot->child_session_id;
            ev.local = false;
            ev.stop_reason = stop_reason;
            ev.last_assistant_message = (summary == kEmptyFinalReply) ? std::string{} : summary;
            ev.running_children = end_running_children;
            lifecycle_outbox_.push_back({std::move(ev), bus});
          }
        }
        drainLifecycleEvents();
        // 线程即将结束：把 slot->worker 移出并 detach，避免可 join 的 std::thread 一直留到 shutdown
        {
          std::thread self;
          {
            std::scoped_lock lk(mu_);
            if (slot->worker.joinable() && slot->worker.get_id() == std::this_thread::get_id()) {
              self = std::move(slot->worker);
            }
          }
          if (self.joinable()) self.detach();
        }
            });
          });
    } catch (...) {
      thread_create_failed = true;
    }
    if (!gate_token_ok || thread_create_failed) {
      // 回滚槽位；调用方 guard 仍持有名称/名额，由其析构统一释放。先解锁再写父日志，避免锁序耦合。
      slots_.erase(slot->agent_id);
      cv_.notify_all();
      lk.unlock();
      if (thread_create_failed) {
        record_failed_start("Failed to start external provider worker thread.");
        return Error::make(ErrorDomain::Internal, "EXTERNAL_SUBAGENT_START_FAILED",
                           "Failed to start external provider worker thread.");
      }
      record_failed_start("External provider registration changed before worker start.");
      return Error::make(ErrorDomain::Tool, "EXTERNAL_PROVIDER_CHANGED",
                         "External provider '" + provider +
                             "' changed or was unloaded before its worker started; retry the subagent call.",
                         /*retry=*/true);
    }
    slot->runner_tid = slot->worker.get_id();
    // 只有槽位和 worker 真正提交成功后才把名称/名额所有权转交给运行槽。
    releaseReservedMemberNameLocked(slot->parent_session_id, slot->name);
    if (!release_reserved_root_id.empty()) releaseActiveSlotLocked(release_reserved_root_id);
  }
  return view;
}

std::string AsyncAgentRegistry::registerCompleted(std::string parent_session_id,
                                                  std::string role,
                                                  bool forked,
                                                  std::shared_ptr<AgentLoop> child_loop,
                                                  std::string final_reply,
                                                  std::string preferred_name) {
  std::scoped_lock lk(mu_);
  auto slot = std::make_shared<AgentSlot>();
  const uint64_t seq = next_seq_++;
  slot->agent_id = "agent_" + std::to_string(seq);
  if (preferred_name.empty()) {
    for (uint64_t ord = 1;; ++ord) {
      std::string cand = "agent-" + std::to_string(ord);
      if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
        slot->name = std::move(cand);
        break;
      }
    }
  } else {
    slot->name = std::move(preferred_name);
  }
  slot->child_session_id = child_loop ? child_loop->sessionId() : std::string{};
  slot->parent_session_id = std::move(parent_session_id);
  slot->role = role.empty() ? "Subagent" : std::move(role);
  slot->forked = forked;
  // 结算后的子会话只保留持久记录；本地 AgentLoop 由 SessionManager 按 LRU 管理，后续消息冷恢复
  slot->loop.reset();
  slot->running = false;
  slot->completed_turns = 1;
  slot->last_reply = std::move(final_reply);
  slots_[slot->agent_id] = slot;
  releaseReservedMemberNameLocked(slot->parent_session_id, slot->name);
  return slot->agent_id;
}

std::vector<ManagedAgentView> AsyncAgentRegistry::listForParent(std::string_view parent_session_id) const {
  if (!parent_session_id.empty()) hydrateSubagentTreeFromLogs(parent_session_id);
  std::scoped_lock lk(mu_);
  std::vector<ManagedAgentView> out;
  for (const auto& [_, s] : slots_) {
    if (parent_session_id.empty() || s->parent_session_id == parent_session_id) {
      out.push_back(toViewLocked(*s, parent_session_id));
    }
  }
  std::sort(out.begin(), out.end(),
            [](const ManagedAgentView& a, const ManagedAgentView& b) { return a.agent_id < b.agent_id; });
  return out;
}

std::vector<ManagedAgentView> AsyncAgentRegistry::listTreeForRoot(std::string_view root_session_id) const {
  if (root_session_id.empty()) return {};
  hydrateSubagentTreeFromLogs(root_session_id);
  std::scoped_lock lk(mu_);
  std::vector<ManagedAgentView> out;

  std::unordered_set<std::string> tree_parents{std::string(root_session_id)};
  bool progressed = true;
  while (progressed) {
    progressed = false;
    for (const auto& [_, s] : slots_) {
      if (s->child_session_id.empty()) continue;
      if (tree_parents.contains(s->parent_session_id) && !tree_parents.contains(s->child_session_id)) {
        tree_parents.insert(s->child_session_id);
        out.push_back(toViewLocked(*s, root_session_id));
        progressed = true;
      }
    }
  }
  std::sort(out.begin(), out.end(),
            [](const ManagedAgentView& a, const ManagedAgentView& b) { return a.agent_id < b.agent_id; });
  return out;
}

std::string AsyncAgentRegistry::memberNameOf(std::string_view root_session_id,
                                             std::string_view session_id) const {
  if (!root_session_id.empty() && session_id == root_session_id) return "lead";
  if (!root_session_id.empty()) hydrateSubagentTreeFromLogs(root_session_id);
  std::scoped_lock lk(mu_);
  for (const auto& [_, s] : slots_) {
    if (!s->child_session_id.empty() && s->child_session_id == session_id) {
      return computeFullPathLocked(root_session_id, *s);
    }
  }
  return std::string(session_id);
}

Result<std::pair<std::string, std::string>> AsyncAgentRegistry::resolveMemberInTree(
    std::string_view root_session_id,
    std::string_view token) const {
  if (token == "lead" || (!root_session_id.empty() && token == root_session_id)) {
    return std::make_pair(std::string(root_session_id), std::string("lead"));
  }
  const auto tree = listTreeForRoot(root_session_id);
  for (const auto& m : tree) {
    if (m.diagnostic.empty() && (m.mode == "one-shot" || m.mode == "unknown")) continue;
    if (m.full_path == token || m.name == token || m.agent_id == token || m.child_session_id == token) {
      return std::make_pair(m.child_session_id, m.full_path);
    }
  }
  const ManagedAgentView* unique_role = nullptr;
  int role_matches = 0;
  for (const auto& m : tree) {
    if (m.diagnostic.empty() && (m.mode == "one-shot" || m.mode == "unknown")) continue;
    if (m.role == token) {
      unique_role = &m;
      ++role_matches;
    }
  }
  if (role_matches == 1 && unique_role != nullptr) {
    return std::make_pair(unique_role->child_session_id, unique_role->full_path);
  }
  return Error::make(
      ErrorDomain::Tool, "TEAM_MEMBER_NOT_FOUND",
      "agent \"" + std::string(token) + "\" is not a continuable descendant of this task board's root");
}

Result<std::vector<ManagedAgentView>> AsyncAgentRegistry::waitAgents(
    const std::vector<std::string>& agent_ids,
    bool wait_any,
    int64_t timeout_ms,
    std::stop_token stop) {
  if (agent_ids.empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_AGENT_IDS", "agent_ids must not be empty");
  }

  std::stop_callback stop_cb(stop, [this]() {
    {
      std::scoped_lock slk(mu_);
    }
    cv_.notify_all();
  });
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 50));

  std::unique_lock lk(mu_);
  std::vector<std::shared_ptr<AgentSlot>> resolved_slots;
  resolved_slots.reserve(agent_ids.size());
  for (const auto& id : agent_ids) {
    auto s = findSlotFlexibleLocked(id);
    if (!s) {
      return Error::make(ErrorDomain::Tool, "AGENT_NOT_FOUND", "Unknown agent_id: " + id);
    }
    resolved_slots.push_back(std::move(s));
  }

  auto conditionMet = [&]() {
    if (stop.stop_requested() || shutting_down_) return true;
    size_t finished = 0;
    for (const auto& s : resolved_slots) {
      if (!s->running) ++finished;
    }
    return wait_any ? (finished > 0) : (finished == resolved_slots.size());
  };

  cv_.wait_until(lk, deadline, conditionMet);

  std::vector<ManagedAgentView> views;
  views.reserve(resolved_slots.size());
  for (const auto& s : resolved_slots) {
    views.push_back(toViewLocked(*s));
  }
  return views;
}

Result<std::string> AsyncAgentRegistry::sendMessage(std::string_view agent_id,
                                                    std::string message,
                                                    std::weak_ptr<AgentLoop> sender_loop,
                                                    std::stop_token stop,
                                                    size_t max_active) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "send_message cancelled");
  }
  if (message.empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_MESSAGE", "Message cannot be empty");
  }
  auto sender = sender_loop.lock();
  if (!sender) {
    return Error::make(ErrorDomain::Tool, "SENDER_NOT_LIVE", "send_message requires a live calling agent");
  }
  auto sm = smgr_.lock();
  if (!sm) {
    return Error::make(ErrorDomain::Tool, "SESSION_MANAGER_UNAVAILABLE", "SessionManager unavailable");
  }
  const std::string sender_id = sender->sessionId();
  std::string caller_root = sm->resolveRootSessionId(sender_id);
  if (caller_root.empty()) caller_root = sender_id;
  hydrateSubagentTreeFromLogs(caller_root);
  const std::string sender_name = memberNameOf(caller_root, sender_id);

  std::shared_ptr<AgentSlot> slot;
  std::string cold_cid;
  {
    std::scoped_lock lk(mu_);
    // 严格限定在同一根会话后代树内寻址，阻断跨根会话的同名子代理串扰
    std::unordered_set<std::string> tree_parents{caller_root};
    bool progressed = true;
    while (progressed) {
      progressed = false;
      for (const auto& [_, s] : slots_) {
        if (s->child_session_id.empty()) continue;
        if (tree_parents.contains(s->parent_session_id) && !tree_parents.contains(s->child_session_id)) {
          tree_parents.insert(s->child_session_id);
          progressed = true;
        }
      }
    }
    for (const auto& [_, s] : slots_) {
      if (!tree_parents.contains(s->parent_session_id)) continue;
      if (s->agent_id == agent_id || s->name == agent_id ||
          (!s->child_session_id.empty() && s->child_session_id == agent_id) ||
          computeFullPathLocked(caller_root, *s) == agent_id) {
        slot = s;
        break;
      }
    }
    if (!slot && findSlotFlexibleLocked(agent_id)) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_OUT_OF_LINEAGE",
                         "Target subagent '" + std::string(agent_id) +
                             "' does not belong to the current session tree");
    }
    if (!slot) {
      return Error::make(ErrorDomain::Tool, "AGENT_NOT_FOUND",
                         "Unknown agent_id: " + std::string(agent_id));
    }
    if (!slot->child_session_id.empty() && slot->child_session_id == sender_id) {
      return Error::make(ErrorDomain::Tool, "CANNOT_MESSAGE_SELF", "Cannot send_message to current session");
    }
    if (!slot->loop && !slot->child_session_id.empty()) {
      cold_cid = slot->child_session_id;
    }
    if (slot->mode == "external") {
      return Error::make(ErrorDomain::Tool, "NOT_CONTINUABLE",
                         "External subagent '" + std::string(agent_id) +
                             "' is one-shot and does not accept follow-up messages; start a new subagent instead.");
    }
  }

  // 冷水合/已结算的子代理在收到后续消息时按需重挂写句柄，按子会话持久化状态冷恢复
  if (!cold_cid.empty()) {
    auto path = sm->findKnownLogPath(cold_cid);
    if (!path.has_value()) {
      return Error::make(ErrorDomain::Io, "SUBAGENT_LOG_MISSING",
                         "Persisted log not found for subagent " + cold_cid);
    }
    AgentOptions child_opts = buildColdChildOptions(*sm, cold_cid, *sender);
    auto attached = sm->attachForWrite(*path, child_opts);
    if (!attached) return attached.error();
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CANCELLED", "send_message cancelled");
    }
    std::scoped_lock lk(mu_);
    if (!slot->loop) {
      slot->loop = attached.value();
      slot->failed = false;
      slot->last_error.clear();
    }
  }

  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "send_message cancelled");
  }
  {
    std::scoped_lock lk(mu_);
    if (!slot->loop) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_OFFLINE",
                         "Subagent session is not attached: " + std::string(agent_id));
    }
    const std::string text = "Agent " + sender_name + " sent a message: " + message;
    const nlohmann::json source = {
        {"kind", "agent-message"}, {"form", "relay"}, {"senderSessionId", sender_id}};
    if (slot->running) {
      const std::string message_id = slot->loop->enqueueMessageWithSource(text, source, InboxTarget::Steering);
      // 收到新消息意味着子代理之前的最后动作不再是给父代理发消息；后续结算需重新附带 closing text
      slot->omit_closing_text = false;
      return message_id;
    }
    // 空闲目标：按上游语义投递后立即返回；由后台 worker 唤醒新一轮并接管结算通知
    const size_t eff_max = max_active > 0 ? max_active : max_active_.load(std::memory_order_relaxed);
    if (eff_max > 0) {
      const size_t active_now = countRunningInTreeLocked(caller_root) + reserved_active_[caller_root];
      if (active_now >= eff_max) {
        return Error::make(
            ErrorDomain::Tool, "MAX_ACTIVE_SUBAGENTS",
            "Active subagent limit (" + std::to_string(eff_max) +
                ") reached for this session. Wait for running subagents before waking another.");
      }
    }
    return launchWorkerLocked(slot, sender, std::move(message), false, sender_name, sender_id, true,
                                  InboxTarget::Steering, false);
  }
}

void AsyncAgentRegistry::markSentToParent(std::string_view child_session_id, std::string_view call_id) {
  if (child_session_id.empty()) return;
  std::scoped_lock lk(mu_);
  for (auto& [_, s] : slots_) {
    if (s->child_session_id == child_session_id) {
      s->omit_closing_text = true;
      if (s->loop) {
        s->loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          s->omit_mark_seq = evs.empty() ? 0 : evs.back().seq;
          if (!call_id.empty()) {
            // 以本次 send_message 自己的调用开始事件为界，而不是最后一条事件：
            // 同一 PTC 并发波次中排在其后的工具开始事件可能已先落盘，仍需视为“之后还有工具调用”。
            for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
              if (!it->data.is_object()) continue;
              bool matches = false;
              if (it->type == "tool/ptc-dispatch-start") {
                matches = it->data.value("subCallId", std::string{}) == call_id;
              } else if (it->type == "tool/call") {
                matches = it->data.value("callId", std::string{}) == call_id;
              }
              if (matches) {
                s->omit_mark_seq = it->seq;
                break;
              }
            }
          }
        });
      }
      return;
    }
  }
}

Result<ManagedAgentView> AsyncAgentRegistry::interruptAgent(std::string_view agent_id) {
  std::shared_ptr<AgentSlot> slot_ptr;
  std::shared_ptr<AgentLoop> loop_to_cancel;
  ManagedAgentView view;
  {
    std::scoped_lock lk(mu_);
    slot_ptr = findSlotFlexibleLocked(agent_id);
    if (!slot_ptr) {
      return Error::make(ErrorDomain::Tool, "AGENT_NOT_FOUND",
                         "Unknown agent_id: " + std::string(agent_id));
    }
    if (slot_ptr->running) {
      slot_ptr->cancel_pending = true;
      slot_ptr->run_stop_src.request_stop();
      loop_to_cancel = slot_ptr->loop;
    }
    view = toViewLocked(*slot_ptr);
  }

  if (loop_to_cancel) {
    // 对齐原版 manager.ts interrupt()：只投递取消并立即返回，不等待子代理退出；保留已排队消息
    loop_to_cancel->cancel({AgentCancelCause::Kind::Parent, "interrupted by parent agent"}, /*keep_inbox=*/true);
  }
  return view;
}

}  // namespace dsh::agent
