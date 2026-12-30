#include "agent/agent_loop.h"
#include "agent/agent_loop_internal.h"

#include "agent/dynamic_skill_registry.h"
#include "agent/goal_state.h"
#include "agent/latest_reminder.h"
#include "agent/preset_registry.h"
#include "agent/ptc_executor.h"
#include "agent/session_repair.h"
#include "agent/surface.h"
#include "agent/system_prompt.h"
#include "agent/todo_reminder.h"
#include "agent/token_meter.h"
#include "agent/tool_batch.h"
#include "agent/turn_maintenance.h"
#include "agent/workspace_changes.h"
#include "agent/workspace/workspace_registry.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/ds_session_log_slice.h"
#include "compat/paths.h"
#include "llm/types.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <unordered_set>

#if defined(_WIN32)
#  include <malloc.h>
#endif

namespace dsh::agent {

using namespace detail;

namespace {

std::filesystem::path environmentCanonicalPath(const std::filesystem::path& path) {
  std::error_code ec;
  auto canon = std::filesystem::weakly_canonical(path, ec);
  if (ec || canon.empty()) canon = path.lexically_normal();
  auto ws = canon.generic_wstring();
#if defined(_WIN32)
  // 与 WorkspaceRegistry 保存的规范路径一致；MSVC canonical 系列的扩展长度前缀不属于目录名。
  if (ws.rfind(L"\\\\?\\UNC\\", 0) == 0) ws = L"\\\\" + ws.substr(8);
  else if (ws.rfind(L"\\\\?\\", 0) == 0) ws = ws.substr(4);
#endif
  return std::filesystem::path(std::move(ws));
}

std::string environmentPathKey(const std::filesystem::path& path) {
  auto canon = environmentCanonicalPath(path);
  std::string key = utf::wideToUtf8(canon.generic_wstring());
#if defined(_WIN32)
  for (char& ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
#endif
  return key;
}

std::string environmentLexicalPathKey(const std::filesystem::path& path) {
  std::string key = utf::wideToUtf8(path.lexically_normal().generic_wstring());
#if defined(_WIN32)
  for (char& ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
#endif
  return key;
}

std::string environmentComponentKey(const std::filesystem::path& component) {
  std::string key = utf::wideToUtf8(component.generic_wstring());
#if defined(_WIN32)
  for (char& ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
#endif
  return key;
}

bool environmentPathWithin(const std::filesystem::path& root, const std::filesystem::path& candidate) {
  if (root.empty() || candidate.empty()) return false;
  auto r = root.begin();
  auto c = candidate.begin();
  for (; r != root.end(); ++r, ++c) {
    if (c == candidate.end()) return false;
    if (environmentComponentKey(*r) != environmentComponentKey(*c)) return false;
  }
  return true;
}

struct EnvironmentUsableDirectory {
  std::string display;
  std::filesystem::path physical;
  std::string canonical_key;
};

// 与上游 usableDirectories 对齐：环境顺序、存在且不经符号链接/别名、排除主 cwd 及子目录、保留最外层。
std::vector<EnvironmentUsableDirectory> usableEnvironmentDirectories(
    const std::vector<std::string>& listed, const std::string& main_cwd) {
  std::filesystem::path main_path = std::filesystem::path(utf::utf8ToWide(main_cwd)).lexically_normal();
  std::error_code main_ec;
  auto main_canon = environmentCanonicalPath(main_path);
  if (!main_ec && std::filesystem::is_directory(main_canon, main_ec)) main_path = main_canon;

  std::vector<EnvironmentUsableDirectory> present;
  std::unordered_set<std::string> seen;
  std::unordered_set<std::string> seen_canonical;
  for (const auto& raw : listed) {
    if (raw.empty() || !seen.insert(raw).second) continue;
    std::filesystem::path recorded(utf::utf8ToWide(raw));
    if (!recorded.is_absolute()) continue;
    std::error_code ec;
    auto physical = environmentCanonicalPath(recorded);
    if (!std::filesystem::is_directory(physical, ec)) continue;
    // strongly canonical 路径必须与记录路径的规范拼写相同；符号链接/别名地址不算该目录。
    if (environmentPathKey(physical) != environmentLexicalPathKey(recorded)) continue;
    // 同一物理目录的不同拼写（大小写/斜杠/相对段归一）在 canonical 后按 key 去重，提示与环境顺序取首个。
    const std::string canonical_key = environmentPathKey(physical);
    if (!seen_canonical.insert(canonical_key).second) continue;
    if (!main_path.empty() && environmentPathWithin(main_path, physical)) continue;
    present.push_back({raw, std::move(physical), canonical_key});
  }
  std::vector<EnvironmentUsableDirectory> out;
  for (size_t i = 0; i < present.size(); ++i) {
    bool contained = false;
    for (size_t j = 0; j < present.size(); ++j) {
      if (i == j) continue;
      if (environmentPathWithin(present[j].physical, present[i].physical) &&
          present[j].canonical_key != present[i].canonical_key) {
        contained = true;
        break;
      }
    }
    // 后续候选项仍需与已保留项比较包含关系，不能移动掏空 present[i]。
    if (!contained) out.push_back(present[i]);
  }
  return out;
}

bool isTokenWhitespaceBoundary(std::string_view text, size_t pos, bool backward) noexcept {
  if (backward) {
    if (pos == 0) return true;
    const unsigned char prev = static_cast<unsigned char>(text[pos - 1]);
    if (std::isspace(prev)) return true;
    // 兼容 UTF-8 NBSP (U+00A0) 与中文全角空格 (U+3000)
    if (pos >= 2 && static_cast<unsigned char>(text[pos - 2]) == 0xC2 && prev == 0xA0) return true;
    if (pos >= 3 && static_cast<unsigned char>(text[pos - 3]) == 0xE3 &&
        static_cast<unsigned char>(text[pos - 2]) == 0x80 && prev == 0x80) return true;
    return false;
  }
  if (pos >= text.size()) return true;
  const unsigned char cur = static_cast<unsigned char>(text[pos]);
  if (std::isspace(cur)) return true;
  if (pos + 1 < text.size() && cur == 0xC2 && static_cast<unsigned char>(text[pos + 1]) == 0xA0) return true;
  if (pos + 2 < text.size() && cur == 0xE3 &&
      static_cast<unsigned char>(text[pos + 1]) == 0x80 &&
      static_cast<unsigned char>(text[pos + 2]) == 0x80) return true;
  return false;
}

// 全文匹配空白边界的 kebab-case `/skill-name` 手势，并按首次出现顺序去重
void extractInvokedSkillNamesFromText(std::string_view text,
                                      std::vector<std::string>& out,
                                      std::unordered_set<std::string>& seen) {
  auto isLowerAlnum = [](unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
  };
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '/') continue;
    if (!isTokenWhitespaceBoundary(text, i, /*backward=*/true)) continue;
    size_t j = i + 1;
    if (j >= text.size() || !isLowerAlnum(static_cast<unsigned char>(text[j]))) continue;
    bool valid = true;
    bool prev_dash = false;
    while (j < text.size()) {
      const unsigned char c = static_cast<unsigned char>(text[j]);
      if (isLowerAlnum(c)) {
        prev_dash = false;
        ++j;
      } else if (c == '-') {
        if (prev_dash) {
          valid = false;
          break;
        }
        prev_dash = true;
        ++j;
      } else {
        break;
      }
    }
    if (!valid || prev_dash) continue;
    if (!isTokenWhitespaceBoundary(text, j, /*backward=*/false)) continue;
    std::string name(text.substr(i + 1, j - (i + 1)));
    if (seen.insert(name).second) {
      out.push_back(std::move(name));
    }
    i = (j > 0) ? (j - 1) : i;
  }
}

bool isDirectUserInputMessage(const llm::Message& msg) noexcept {
  if (!msg.source.is_object()) return true;
  const std::string kind = msg.source.value("kind", std::string{});
  return kind == "user" || kind.empty();
}

// 扫描本轮直接用户输入中的 `/skill-name` 手势，委托统一 4 级技能解析并渲染为 skill-invocation 注入消息
std::vector<llm::Message> resolveExplicitSkillInvocations(
    const std::vector<llm::Message>& messages,
    const ResolvedSessionPreset& preset,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& ws_opt,
    const std::shared_ptr<DynamicSkillRegistry>& dyn_skills,
    const std::vector<compat::SkillDescriptor>* extra_skills,
    const SkillQueryContext& qctx,
    bool skills_enabled) {
  if (!skills_enabled) return {};

  std::vector<std::string> candidate_names;
  std::unordered_set<std::string> seen_names;
  for (const auto& msg : messages) {
    if (!isDirectUserInputMessage(msg)) continue;
    for (const auto& blk : msg.content) {
      if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
        extractInvokedSkillNamesFromText(blk.text, candidate_names, seen_names);
      }
    }
  }
  if (candidate_names.empty()) return {};

  std::vector<llm::Message> injections;
  for (const auto& name : candidate_names) {
    if (preset.excluded_skills.contains(name)) continue;
    auto resolved = resolveSkillContentForSession(
        name, dsh_home, ws_opt, dyn_skills, !qctx.is_remote_host,
        /*require_user_invocable=*/true, qctx, nullptr, extra_skills);
    if (!resolved.has_value()) continue;

    llm::Message sk_msg;
    sk_msg.id = "msg-" + crypto::randomUuidV4();
    sk_msg.role = llm::Message::Role::User;
    sk_msg.source = {
        {"kind", "skill-invocation"},
        {"name", resolved->name},
        {"form", "instructions"},
    };
    sk_msg.content.push_back({llm::ContentBlock::Type::Text, std::move(resolved->rendered_xml)});
    injections.push_back(std::move(sk_msg));
  }
  return injections;
}

}  // namespace

Result<bool> AgentLoop::runSingleTurn(std::vector<llm::Message> claimed_inputs,
                                      std::vector<compat::SessionEvent> claim_splices,
                                      std::stop_token turn_stop) {
  const int turn = ++last_turn_;
  // turn/start 落盘前失败时，claim splice 尚未写入日志：只撤销内存认领还原队列，绝不追加归还事件
  auto undoUnpersistedClaim = [this]() {
    std::scoped_lock lk(mu_);
    inbox_.undoUnpersistedClaims();
  };

  // 判定本轮是否为直接人类轮次以及连续自主 Goal 轮数（供 Goal 权威校验与 3 轮 blocked 阈值校验）
  {
    bool has_goal_input = false;
    bool has_direct_human_input = false;
    for (const auto& cm : claimed_inputs) {
      if (cm.source.is_object()) {
        const std::string sk = cm.source.value("kind", std::string{});
        if (sk == "goal") {
          has_goal_input = true;
        } else if (sk == "user" || sk.empty()) {
          has_direct_human_input = true;
        }
      } else {
        has_direct_human_input = true;
      }
    }
    if (has_goal_input && !has_direct_human_input) {
      is_direct_human_turn_.store(false, std::memory_order_release);
      consecutive_goal_rounds_.fetch_add(1, std::memory_order_acq_rel);
    } else {
      is_direct_human_turn_.store(true, std::memory_order_release);
      consecutive_goal_rounds_.store(0, std::memory_order_release);
    }
  }

  // 未记录预设的会话在首轮开始前补记 agent-preset/selected，确保重放与回溯走同一组合
  {
    std::string cur_preset_id;
    {
      std::scoped_lock lk(mu_);
      options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
      cur_preset_id = options_.preset;
    }
    const auto pstate = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      return compat::resolveSessionPresetState(sessionHeader(), evs);
    });
    if (pstate.recorded_preset.empty() && !cur_preset_id.empty()) {
      if (auto pr = appendDomainEvent("agent-preset/selected", {{"agentPreset", cur_preset_id}}); !pr) {
        undoUnpersistedClaim();
        return pr.error();
      }
    }
  }

  if (auto r = appendEvent({"turn/start", 0, nowMs(), {{"turn", turn}}}); !r) {
    undoUnpersistedClaim();
    return r.error();
  }
  // 在 turn/start 之后、step/start 之前持久化本轮认领的 inbox splice
  if (!claim_splices.empty()) {
    if (auto r = appendEventBatch(std::move(claim_splices)); !r) {
      undoUnpersistedClaim();
      return r.error();
    }
  }

  // 回合级本地 Git 变更追踪（单条 git 命令 3s 硬超时，绝不阻塞工具调用）
  TurnWorkspaceChangesTracker ws_changes(options().workspace_root);
  ws_changes.captureBaseline(turn_stop);

  bool turn_closed_cleanly = false;
  struct OpenTurnStepGuard {
    AgentLoop* self;
    bool* closed_flag;
    ~OpenTurnStepGuard() {
      if (*closed_flag) return;
      // catch 路径：先在 turn/end 之前归还尚未打开 step 的认领消息（已被 cancel 清空时不归还）
      (void)self->returnPendingInboxClaims();
      auto closers = self->withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
        return computeInterruptedTurnClosers(evs, 0, nowMs());
      });
      bool closes_turn = false;
      for (const auto& ev : closers) {
        if (ev.type == "turn/end") closes_turn = true;
      }
      if (!closers.empty()) {
        if (auto wr = self->appendEventBatch(std::move(closers)); wr) {
          if (closes_turn) {
            std::scoped_lock lk(self->mu_);
            self->inbox_.markTurnEnded("interrupted");
          }
        }
      }
    }
  } turn_guard{this, &turn_closed_cleanly};

  RequestHeaderTracker header_tracker = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
    return RequestHeaderTracker(evs);
  });

  std::vector<llm::Message> pending_user_msgs = std::move(claimed_inputs);
  std::string end_kind = "completed";
  std::optional<Error> end_error;
  bool concluded_by_tool = false;
  bool max_tokens_sticky = false;  // max-tokens 为粘性结束原因，后续正常完成不降级
  bool boot_extra_emitted = (initial_next_seq_ > 0);
  std::string environment_followed_id;  // 本轮锁定的已保存环境 id；记录只写一次，轮中不变
  std::vector<std::string> environment_listed;  // 本轮首步从环境 resources 取得的附加目录候选（不含主 cwd）
  auto emitStepEnd = [&](int s) { return appendEvent({"step/end", 0, nowMs(), {{"turn", turn}, {"step", s}}}); };

  // 0 表示不设硬步数上限；正整数表示显式步数限制
  const int max_steps = options().max_steps_per_turn;
  for (int step = 1;; ++step) {
    if (max_steps > 0 && step > max_steps) {
      end_kind = "blocked";
      break;
    }
    if (turn_stop.stop_requested()) {
      end_kind = "aborted";
      break;
    }

    ResolvedSessionPreset resolved_preset;
    AgentOptions opts_snap;
    std::optional<std::pair<bool, bool>> plan_intent_to_commit;
    bool force_disable_plan_event = false;
    {
      std::scoped_lock lk(mu_);
      options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
      resolved_preset = AgentPresetRegistry::shared().resolveForSession(options_.preset, options_.selection.model);
      if (!resolved_preset.allow_plan_mode) {
        pending_plan_intent_.reset();
        if (plan_mode_.exchange(false, std::memory_order_acq_rel)) {
          force_disable_plan_event = true;
        }
      } else if (pending_plan_intent_.has_value()) {
        plan_intent_to_commit = pending_plan_intent_;
        pending_plan_intent_.reset();
      }
      opts_snap = options_;
    }
    // 在 pre-step 边界提交被禁用预设的强制退出或延迟 Plan 意图，确保不撕裂上一步前缀缓存与工具批次
    if (force_disable_plan_event) {
      if (auto pr = appendEvent({"plan/mode", 0, nowMs(), {{"active", false}}}); !pr) {
        return pr.error();
      }
    } else if (plan_intent_to_commit.has_value()) {
      const auto [target_active, narrate] = *plan_intent_to_commit;
      if (target_active) {
        plan_entered_.store(true, std::memory_order_release);
      }
      const bool prev_active = plan_mode_.exchange(target_active, std::memory_order_acq_rel);
      if (prev_active != target_active) {
        if (auto pr = appendEvent({"plan/mode", 0, nowMs(), {{"active", target_active}}}); !pr) {
          return pr.error();
        }
        if (narrate) {
          pending_user_msgs.push_back(buildPlanModeNoticeMessage(target_active));
        }
      }
    }

    ScopedToolFilter merged_filter = mergeToolFilters(resolved_preset.tool_filter, opts_snap.tool_filter);

    SessionBootstrapContext boot{makeSessionRef(), resolved_preset.load_agents_md, resolved_preset.load_skills, {}, {}, turn, step, {}};
    if (bus_) bus_->runWaterfall<SessionBootstrapContext>(boot, [](SessionBootstrapContext&) {});
    // 插件声明遮蔽的工具（如 Timeline 开启 replace_todo 时遮蔽 todo_write）统一并入 merged_filter，同时覆盖标准模式与 PTC SDK
    for (const auto& mt : boot.masked_tools) merged_filter.deny.insert(mt);
    if (!resolved_preset.load_agents_md) boot.enable_default_agents_md = false;
    if (!resolved_preset.load_skills) boot.enable_default_skills = false;

    const auto dsh_home = compat::resolveDshHome();
    std::optional<std::filesystem::path> ws_opt;
    if (!boot.session.workspace_uri.empty() && boot.session.workspace_uri.find("://") == std::string::npos) {
      std::filesystem::path ws_path(utf::utf8ToWide(boot.session.workspace_uri));
      std::error_code ec;
      if (std::filesystem::exists(ws_path, ec)) ws_opt = std::move(ws_path);
    }

    std::shared_ptr<IExecutionWorld> environment_world =
        opts_snap.world_resolver ? opts_snap.world_resolver(boot.session.session_id, boot.session.workspace_uri)
                                 : opts_snap.world;
    const bool is_remote_host = (environment_world && environment_world->isRemote());
    const SkillQueryContext skill_qctx{boot.session.delegation_depth, is_remote_host, boot.session.session_id};
    const auto dyn_skills = tools_ ? tools_->dynamicSkills() : nullptr;
    auto all_skills = collectStepActiveSkills(boot, resolved_preset, dsh_home, ws_opt, dyn_skills.get(), skill_qctx);
    if (!boot.enable_default_skills || all_skills.empty()) merged_filter.deny.insert("skill");

    // 扫描本轮直接用户输入中的 `/skill-name` 手势，提前预解析以便同类工具在同步激活并在 user/message 之后落盘
    auto skill_invocation_msgs = resolveExplicitSkillInvocations(
        pending_user_msgs, resolved_preset, dsh_home, ws_opt, dyn_skills, &boot.extra_skills, skill_qctx,
        boot.enable_default_skills);

    const bool cur_team_mode =
        (resolved_preset.id != "minimal" && tools_) ? tools_->isTeamModeEnabled(sessionId()) : false;
    std::unordered_set<std::string> loaded_skills;
    std::unordered_set<std::string> loaded_mcp_tools;
    withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      loaded_skills = collectLoadedSkillsFromEvents(evs, resolved_preset.execution_mode == ToolExecutionMode::Ptc);
      loaded_mcp_tools = collectLoadedMcpToolsFromEvents(evs);
    });
    for (const auto& pm : pending_user_msgs) {
      if (pm.source.is_object()) {
        const std::string sk_kind = pm.source.value("kind", "");
        if (sk_kind == "skill" || sk_kind == "skill-invocation") {
          const std::string sk_name = pm.source.value("name", "");
          if (!sk_name.empty()) loaded_skills.insert(sk_name);
        }
      }
    }
    for (const auto& sm : skill_invocation_msgs) {
      if (sm.source.is_object()) {
        const std::string sk_name = sm.source.value("name", "");
        if (!sk_name.empty()) loaded_skills.insert(sk_name);
      }
    }

    StepPrepareContext step_ctx{boot.session, turn, step, opts_snap.selection, {}, {}};
    ToolActivationContext act_ctx;
    act_ctx.preset = resolved_preset.id;
    act_ctx.delegation_depth = step_ctx.session.delegation_depth;
    act_ctx.plan_mode = step_ctx.session.plan_mode;
    act_ctx.plan_entered = plan_entered_.load(std::memory_order_acquire);
    act_ctx.model_supports_images = modelSupportsImages(providers_, step_ctx.selection);
    act_ctx.team_mode = cur_team_mode;
    act_ctx.loaded_skills = std::move(loaded_skills);
    act_ctx.session_id = step_ctx.session.session_id;
    act_ctx.loaded_mcp_tools = std::move(loaded_mcp_tools);
    auto visible_schemas = (resolved_preset.execution_mode == ToolExecutionMode::Ptc)
                               ? std::vector<llm::ToolSchema>{PtcToolExecutor::runCodeSchema()}
                               : (tools_ ? tools_->schemasFor(act_ctx, &merged_filter) : std::vector<llm::ToolSchema>{});
    // toolOrder 每次组装实时读取：预设级显式配置优先，否则读全局 PromptLiveSettings（含失败保留上次有效顺序）
    const auto effective_tool_order =
        resolved_preset.tool_order.has_value()
            ? resolved_preset.tool_order
            : (opts_snap.prompt_live_settings ? opts_snap.prompt_live_settings->currentToolOrder()
                                              : std::optional<std::vector<std::string>>{});
    std::vector<std::string> known_tool_names =
        tools_ ? tools_->registeredToolNames() : std::vector<std::string>{};
    // PTC 根声明 run_code（由模型直接可见），Native 根不声明它
    if (resolved_preset.execution_mode == ToolExecutionMode::Ptc) {
      known_tool_names.push_back("run_code");
    }
    auto ordered_schemas = orderToolSchemas(visible_schemas, effective_tool_order, known_tool_names);
    if (!ordered_schemas) {
      // 未注册工具等组装错误在 step/start 前阻断本轮，不发送 LLM 请求，写入 turn/end(error)
      end_kind = "error";
      end_error = ordered_schemas.error();
      break;
    }
    step_ctx.tool_schemas = std::move(*ordered_schemas);
    if (resolved_preset.execution_mode == ToolExecutionMode::Ptc && tools_) {
      if (auto ptc_rt = tools_->ptcRuntime(); ptc_rt && ptc_rt->consumeStateLost(sessionId())) {
        step_ctx.tail_reminders.push_back(
            "This session has a fresh persistent TypeScript PTC environment for `run_code`. "
            "Recreate variables, functions, and object handles before using them. "
            "Check files and completed external actions before repeating work.");
      }
    }
    if (bus_) bus_->runWaterfall<StepPrepareContext>(step_ctx, [](StepPrepareContext&) {});

    const llm::ModelSelection& sel = step_ctx.selection;
    auto provider = providers_ ? providers_->find(sel.provider) : nullptr;
    if (!provider) {
      end_kind = "error";
      end_error = Error::make(ErrorDomain::Llm, "UNKNOWN_PROVIDER", "Provider route not registered: " + sel.provider);
      break;
    }

    std::vector<PromptSectionSpec> boot_sys_sections;
    std::vector<RuntimeContextEntry> boot_rt_entries;
    for (const auto& bi : boot.extra_items) {
      if (bi.content.empty()) continue;
      if (bi.target == SessionBootstrapItem::Target::SystemPrompt) {
        PromptSectionSpec sec;
        sec.name = bi.name.empty() ? bi.kind : bi.name;
        sec.order = bi.order;
        sec.text = bi.content;
        sec.interpolate = false;
        if (bi.kind == "mcp-instructions" && sec.name.starts_with("mcp:") &&
            sec.name.find(':', 4) == std::string::npos) {
          sec.retirement_notice = "The earlier instructions supplied by MCP server \"" +
                                  sec.name.substr(4) + "\" no longer apply.";
        } else if (sec.name == "sidechat:policy") {
          sec.retirement_notice =
              "The earlier side-conversation read-only default no longer applies; "
              "handle requests under this session's normal permissions and instructions.";
        }
        boot_sys_sections.push_back(std::move(sec));
      } else if (bi.target == SessionBootstrapItem::Target::RuntimeContext) {
        boot_rt_entries.push_back({
            bi.name.empty() ? bi.kind : bi.name,
            bi.order,
            bi.content,
            bi.required,
        });
      }
    }

    // environment/change 写点：每轮第一次 step 开始前，仅在日志从未记录时补记一次。
    if (step == 1) {
      environment_followed_id.clear();
      withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        for (const auto& ev : evs) {
          if (ev.type == "environment/change" && ev.data.is_object() && ev.data.contains("id") &&
              ev.data["id"].is_string() && !ev.data["id"].get_ref<const std::string&>().empty()) {
            environment_followed_id = ev.data["id"].get<std::string>();
          }
        }
      });
      if (environment_followed_id.empty()) {
        std::string candidate;
        if (opts_snap.workspace_registry) {
          if (auto ws = opts_snap.workspace_registry->resolveBySession(sessionId());
              ws && !ws->default_environment_id.empty()) {
            candidate = ws->default_environment_id;
          }
        }
        if (candidate.empty() && sessionHeader().origin.has_value() &&
            *sessionHeader().origin == "subagent") {
          // 每次无记录的首步 live 查父创建者；父已 dispose/不再活跃则不继承旧快照。
          if (auto manager = opts_snap.creator_session_manager.lock()) {
            std::string creator_id = opts_snap.creator_session_id;
            if (creator_id.empty() && sessionHeader().parent_session.has_value()) {
              creator_id = *sessionHeader().parent_session;
            }
            if (auto creator = manager->findLiveSession(creator_id)) {
              candidate = creator->currentEnvironmentId();
            }
          }
        }
        if (!candidate.empty()) {
          // 记录必须先落盘再应用本轮；写入失败终止本轮并走现有错误返回，下一轮重试。
          if (auto er = appendDomainEvent("environment/change", nlohmann::json{{"id", candidate}}); !er) {
            return er.error();
          }
          environment_followed_id = candidate;
        }
      }
      // 本轮只读取一次环境资源列表；后续步不因 Registry 更新而扩缩候选，只重验可用性。
      environment_listed.clear();
      if (!environment_followed_id.empty() && opts_snap.workspace_registry) {
        const auto env = opts_snap.workspace_registry->environment(environment_followed_id);
        if (env.has_value()) {
          // 与上游 otherDirectories 一致：只排除会话 header 记录的起始目录（cwd），
          // 工作区主目录若与 cwd 不同（cwd 位于子目录或 worktree）仍保留为附加目录。
          const std::string session_cwd = sessionHeader().cwd.value_or(std::string{});
          for (const auto& res : env->resources) {
            if (res.kind == "dir" && !res.path.empty() && res.path != session_cwd) {
              environment_listed.push_back(res.path);
            }
          }
        }
      }
    }
    // 与上游 mainFolder 对齐：主目录以会话 header.cwd 为准，而非可能需要让位的当前工作目录。
    const std::string environment_main_cwd = sessionHeader().cwd.value_or(std::string{});
    const auto usable_environment_dirs = usableEnvironmentDirectories(environment_listed, environment_main_cwd);
    if (environment_world) {
      std::vector<std::string> roots;
      roots.reserve(usable_environment_dirs.size());
      for (const auto& dir : usable_environment_dirs) roots.push_back(utf::wideToUtf8(dir.physical.wstring()));
      // 候选根随环境保存在本会话世界；LocalWorld 仅在 WorkspaceWrite 下把它们当作授权/沙箱可写根，
      // 只读/全权不生效，但保留候选以便单次放弃只读提权（clone）仍带会话 extras。
      environment_world->setSessionEnvironmentWritableRoots(roots);
    }
    if (!usable_environment_dirs.empty()) {
      nlohmann::json dirs_json = nlohmann::json::array();
      for (const auto& dir : usable_environment_dirs) dirs_json.push_back(dir.display);
      boot_rt_entries.push_back({"session-environment:other-directories", 105,
          "Other directories of this session: " + dirs_json.dump() + ".", true});
    }

    const bool include_harness_identity =
        opts_snap.prompt_live_settings
            ? opts_snap.prompt_live_settings->include_harness_identity.load(std::memory_order_acquire)
            : opts_snap.include_harness_identity;
    const bool include_runtime_context =
        opts_snap.prompt_live_settings
            ? opts_snap.prompt_live_settings->include_runtime_context.load(std::memory_order_acquire)
            : opts_snap.include_runtime_context;
    const SystemPromptAssemblyInput sp_in{resolved_preset,
                                          opts_snap.system_prompt,
                                          sel,
                                          act_ctx,
                                          merged_filter,
                                          tools_.get(),
                                          opts_snap.workspace_root,
                                          opts_snap.sandbox_mode,
                                          opts_snap.approval_policy,
                                          act_ctx.delegation_depth,
                                          opts_snap.subagent_role,
                                          std::move(boot_sys_sections),
                                          std::move(boot_rt_entries),
                                          opts_snap.disable_progress_updates,
                                          include_harness_identity,
                                          include_runtime_context};

    int64_t ctx_win = resolveRouteContextWindow(*providers_, sel.provider, sel.model);
    const auto& current_policy = resolveCompactionPolicy(opts_snap.context_gov, sel.provider, sel.model);
    CompactionSpecError current_spec_error;
    auto current_spec = resolveCompactionSpec(
        current_policy, ctx_win, sel.max_tokens > 0 ? sel.max_tokens : 8192,
        opts_snap.context_gov.auto_compact_trigger_tokens, &current_spec_error);
    current_spec_error.target_key = sel.provider + "/" + sel.model;
    const int64_t compact_trigger = current_spec.has_value() ? current_spec->threshold_tokens : 0;

    const StepRuntimeBundle step_bundle{
        turn, step, ctx_win, compact_trigger, opts_snap, resolved_preset, boot,
        dsh_home, ws_opt, all_skills, sp_in, step_ctx, header_tracker, boot_extra_emitted};

    // 在写入 step/start 与新 user/message 之前执行压力压缩与模型切换旧路由预压缩。
    // pre-step 只测已提交 surface；本步待入列输入不再提前计入，由入列后的溢出恢复兜底。
    bool abort_due_to_model_switch_compaction = false;
    {
      const auto& prev_tools = header_tracker.previousHeaderTools();
      const auto& comp_tools = prev_tools.empty() ? step_ctx.tool_schemas : prev_tools;
      const bool supports_images = act_ctx.model_supports_images;
      auto measureExisting = [&](bool model_supports_images) {
        return withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          return measureConversationTokens(evs, comp_tools, model_supports_images).total_tokens;
        });
      };
      const int64_t existing_toks = measureExisting(supports_images);
      const auto prev_sel_opt = header_tracker.previousSelection();
      const bool model_switched =
          prev_sel_opt.has_value() &&
          (prev_sel_opt->provider != sel.provider || prev_sel_opt->model != sel.model);
      if (model_switched) {
        pressure_failure_target_.clear();
        pressure_failure_count_ = 0;
      }
      if (opts_snap.context_gov.compaction_config_valid && opts_snap.context_gov.compaction_auto) {
        if (model_switched) {
          const llm::ModelSelection& prev_sel = *prev_sel_opt;
          const auto& prev_policy = resolveCompactionPolicy(
              opts_snap.context_gov, prev_sel.provider, prev_sel.model);
          int64_t prev_win = header_tracker.previousContextWindow();
          if (prev_win <= 0) {
            prev_win = resolveRouteContextWindow(*providers_, prev_sel.provider, prev_sel.model);
          }
          CompactionSpecError prev_spec_error;
          auto prev_spec = resolveCompactionSpec(
              prev_policy, prev_win, prev_sel.max_tokens > 0 ? prev_sel.max_tokens : 8192,
              opts_snap.context_gov.auto_compact_trigger_tokens, &prev_spec_error);
          prev_spec_error.target_key = prev_sel.provider + "/" + prev_sel.model;
          auto rollbackWithError = [&](const std::string& reason) -> Error {
            setModelSelection(prev_sel);
            return Error::make(
                ErrorDomain::Llm, "MODEL_SWITCH_COMPACTION_FAILED",
                "Cannot switch to " + sel.provider + "/" + sel.model +
                    ": context compaction failed: " + reason +
                    ". The previous model (" + prev_sel.provider + "/" + prev_sel.model +
                    ") is preserved; retry or select a model with a larger context window.");
          };
          if (!prev_spec.has_value()) {
            end_kind = "error";
            end_error = rollbackWithError(prev_spec_error.message);
            abort_due_to_model_switch_compaction = true;
          } else {
            const bool prev_supports_images = modelSupportsImages(providers_, prev_sel);
            const int64_t prev_existing = measureExisting(prev_supports_images);
            if (prev_existing >= prev_spec->threshold_tokens) {
              auto run_options = makeCompactionRunOptions(
                  prev_policy, CompactionTrigger::Pressure, prev_win,
                  prev_sel.max_tokens > 0 ? prev_sel.max_tokens : 8192);
              run_options.pressure_limit_tokens = prev_spec->threshold_tokens;
              run_options.retain_tokens = prev_spec->retain_tokens;
              CompactionPassReport report;
              auto cr = runCompactionPass(step_bundle, run_options, prev_sel, comp_tools, false, turn_stop, &report);
              if (!cr) {
                if (turn_stop.stop_requested() || cr.error().domain == ErrorDomain::Cancelled) {
                  setModelSelection(prev_sel);
                  return cr.error().domain == ErrorDomain::Cancelled
                             ? cr.error()
                             : Error::make(ErrorDomain::Cancelled, "CANCELLED", "Compaction cancelled");
                }
                end_kind = "error";
                end_error = rollbackWithError(cr.error().message);
                abort_due_to_model_switch_compaction = true;
              } else {
                if (turn_stop.stop_requested()) {
                  setModelSelection(prev_sel);
                  return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Compaction cancelled");
                }
                const int64_t post_total = measureExisting(prev_supports_images);
                if (report.failed || post_total >= prev_spec->threshold_tokens) {
                  const std::string reason = report.failed
                      ? report.error_message
                      : (!report.committed
                             ? "unable to compact conversation history"
                             : ("compaction still above threshold (" + std::to_string(post_total) +
                                " estimated tokens >= threshold " + std::to_string(prev_spec->threshold_tokens) + ")"));
                  end_kind = "error";
                  end_error = rollbackWithError(reason);
                  abort_due_to_model_switch_compaction = true;
                }
              }
            }
          }
        } else if (current_spec.has_value() && existing_toks >= current_spec->threshold_tokens) {
          const std::string target = sel.provider + "/" + sel.model;
          const int64_t failures = pressure_failure_target_ == target ? pressure_failure_count_ : 0;
          const int64_t max_failures = std::max<int64_t>(1, current_policy.max_pressure_failures);
          const bool paused = failures >= max_failures;
          auto run_options = makeCompactionRunOptions(
              current_policy, CompactionTrigger::Pressure, ctx_win, sel.max_tokens);
          run_options.pressure_limit_tokens = current_spec->threshold_tokens;
          run_options.retain_tokens = current_spec->retain_tokens;
          run_options.summary_paused = paused;
          CompactionPassReport report;
          auto cr = runCompactionPass(step_bundle, run_options, sel, comp_tools, false, turn_stop, &report);
          if (!cr) return cr.error();
          if (turn_stop.stop_requested()) {
            return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Compaction cancelled");
          }
          bool failed_attempt = report.failed;
          std::string failure_message = report.error_message;
          if (!failed_attempt && report.committed) {
            const int64_t post_total = measureExisting(supports_images);
            if (post_total >= current_spec->threshold_tokens) {
              failed_attempt = true;
              failure_message = "compaction still above threshold (" + std::to_string(post_total) +
                                " estimated tokens >= threshold " +
                                std::to_string(current_spec->threshold_tokens) + ")";
            }
          }
          if (failed_attempt) {
            const bool too_large =
                report.failed &&
                (report.error_code == "COMPACTION_SUMMARY_TOO_LARGE" ||
                 report.error_code == "CONTEXT_WINDOW_EXCEEDED" ||
                 isContextOverflowError(Error::make(ErrorDomain::Llm, report.error_code, report.error_message)));
            const int64_t count = too_large ? max_failures : failures + 1;
            pressure_failure_target_ = target;
            pressure_failure_count_ = count;
            DSH_LOG_WARN("agent", "step compaction failed: " + failure_message + "; continuing the turn");
            if (count >= max_failures) {
              DSH_LOG_WARN("agent", std::string("step compaction is paused ") +
                                           (too_large
                                                ? "because the summary request does not fit the context window"
                                                : "after " + std::to_string(count) + " consecutive failures") +
                                           " until a compaction succeeds or the model changes");
            }
          }
        } else if (!model_switched && !current_spec.has_value()) {
          const std::string target = sel.provider + "/" + sel.model;
          if (warned_pressure_config_targets_.insert(target).second) {
            DSH_LOG_WARN("agent", "step compaction skipped for " + target + ": " + current_spec_error.message +
                                       "; continuing the turn");
          }
        }
      }
    }
    if (abort_due_to_model_switch_compaction) {
      break;
    }

    const int64_t step_ts = nowMs();
    std::vector<compat::SessionEvent> admit_batch;
    admit_batch.push_back({"step/start", 0, step_ts, {{"turn", turn}, {"step", step}}});
    for (auto& ce : withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
           return buildStepReconcileBatch(evs, sp_in, boot, resolved_preset,
                                          dsh_home, ws_opt, all_skills, boot_extra_emitted,
                                          turn, step, step_ts);
         })) {
      admit_batch.push_back(std::move(ce));
    }

    // 有界 Todo 提醒：若存在未完成 todo 且距上次写入/提醒已满 64 步，则注入带 source.kind="todo-reminder" 的提醒消息
    // PTC 模式下 step_ctx.tool_schemas 仅含 run_code，需检查内核可见工具集以决定是否激活提醒
    const auto ptc_todo_schemas = (resolved_preset.execution_mode == ToolExecutionMode::Ptc && tools_)
                                      ? tools_->schemasFor(act_ctx, &merged_filter)
                                      : std::vector<llm::ToolSchema>{};
    const auto& todo_check_schemas = (resolved_preset.execution_mode == ToolExecutionMode::Ptc)
                                         ? ptc_todo_schemas
                                         : step_ctx.tool_schemas;
    if (auto todo_rem = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          return buildTodoReminderIfDue(evs, todo_check_schemas);
        });
        todo_rem.has_value()) {
      pending_user_msgs.push_back(std::move(*todo_rem));
    }
    for (auto& im : step_ctx.injected_user_messages) {
      pending_user_msgs.push_back(std::move(im));
    }

    // 跨模型续聊前置通知：仅当前模型已实际产出过 assistant/message 且路由变化时前置插入 [model changed]
    {
      const auto prev_route = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
        return findLastAnsweredRequestRoute(evs);
      });
      if (prev_route.has_value() &&
          (prev_route->first != sel.provider || prev_route->second != sel.model)) {
        const bool same_provider = (prev_route->first == sel.provider);
        const std::string from_label =
            same_provider ? prev_route->second : (prev_route->first + "/" + prev_route->second);
        const std::string to_label =
            same_provider ? sel.model : (sel.provider + "/" + sel.model);
        llm::Message model_notice;
        model_notice.id = "msg-" + crypto::randomUuidV4();
        model_notice.role = llm::Message::Role::User;
        model_notice.source = {
            {"kind", "model-selection"},
            {"form", "notice"},
            {"summary", from_label + " \xE2\x86\x92 " + to_label},
        };
        model_notice.content.push_back({
            llm::ContentBlock::Type::Text,
            "[model changed: assistant turns above this point were generated by " + from_label +
                "; the session continues with " + to_label + "]",
        });
        compat::SessionEvent mne{"user/message", 0, step_ts, llm::messageToJson(model_notice)};
        mne.surface_op = true;
        admit_batch.push_back(std::move(mne));
      }
    }

    // 聊天模式在包含真实人类输入的步骤末尾追加日期/星期/平台/语种快照
    if (resolved_preset.enable_latest_reminder) {
      const bool has_human_input = std::any_of(
          pending_user_msgs.begin(), pending_user_msgs.end(),
          [](const llm::Message& m) { return isHumanUserMessage(m); });
      if (has_human_input) {
        pending_user_msgs.push_back(buildLatestReminderMessage(step_ts, opts_snap.ui_locale));
      }
    }

    std::vector<size_t> human_batch_indices;
    for (auto& um : pending_user_msgs) {
      if (um.id.empty()) um.id = "msg-" + crypto::randomUuidV4();
      if (um.source.is_object() && um.source.value("kind", std::string{}) == "user") {
        human_batch_indices.push_back(admit_batch.size());
        // 仅当真实人类新消息到达时重置重复工具检测计数（跨非人类续跑保留连续计数）
        repeat_reminder_.reset();
      }
      compat::SessionEvent ue{"user/message", 0, step_ts, llm::messageToJson(um)};
      ue.surface_op = true;
      admit_batch.push_back(std::move(ue));
    }
    pending_user_msgs.clear();

    // 在本轮用户原始消息之后追加确定性 `/skill-name` 技能指令块，保留用户原文完整不变
    for (auto& sm : skill_invocation_msgs) {
      compat::SessionEvent se{"user/message", 0, step_ts, llm::messageToJson(sm)};
      se.surface_op = true;
      admit_batch.push_back(std::move(se));
    }
    skill_invocation_msgs.clear();

    auto admitted_seqs = appendEventBatch(std::move(admit_batch));
    if (!admitted_seqs) return admitted_seqs.error();
    {
      // step/start 已落盘：本步认领的收件箱消息随 user/message 提交，结算 pending claim
      std::scoped_lock lk(mu_);
      inbox_.markStepStarted();
    }

    if (turn == 1 && step == 1 && !human_batch_indices.empty()) {
      nlohmann::json user_seqs = nlohmann::json::array();
      for (size_t idx : human_batch_indices) user_seqs.push_back(admitted_seqs.value()[idx]);
      const std::string fallback_title = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
        return extractSessionTitle(evs, 48);
      });
      if (!fallback_title.empty()) {
        // 在 write_mu_ + events_mu_ 原子前置条件内复核显式标题，彻底消除与并发异步标题插件的 TOCTOU 竞态
        std::vector<compat::SessionEvent> fb_batch;
        fb_batch.push_back({"session/title",
                            0,
                            nowMs(),
                            {{"title", fallback_title},
                             {"messageSeqs", std::move(user_seqs)},
                             {"source", {{"kind", "fallback"}}}}});
        auto tr = appendEventBatchIf(
            std::move(fb_batch),
            [](const std::vector<compat::SessionEvent>& evs) -> Result<void> {
              for (const auto& ev : evs) {
                if (ev.type == "session/title" && ev.data.is_object() &&
                    ev.data.contains("title") && ev.data["title"].is_string() &&
                    !ev.data["title"].get_ref<const std::string&>().empty()) {
                  const std::string sk = (ev.data.contains("source") && ev.data["source"].is_object())
                                             ? ev.data["source"].value("kind", std::string{})
                                             : std::string{};
                  if (sk != "fallback") {
                    return Error::make(ErrorDomain::Internal, "EXPLICIT_TITLE_EXISTS",
                                       "Explicit session title already recorded");
                  }
                }
              }
              return Result<void>::success();
            });
        if (!tr && tr.error().code != "EXPLICIT_TITLE_EXISTS") return tr.error();
      }
    }

    if (auto hr = reconcileStepRequestHeader(step_bundle); !hr) return hr.error();

    auto llm_out_res = executeStepLlmWithRetry(step_bundle, provider, turn_stop);
    if (!llm_out_res) return llm_out_res.error();
    auto& llm_out = llm_out_res.value();

    if (llm_out.aborted) {
      if (!llm_out.attempt_already_appended) {
        (void)appendEvent(buildAbortedAssistantEvent(llm_out.acc, sel, turn, step, nowMs()));
      }
      (void)emitStepEnd(step);
      end_kind = "aborted";
      break;
    }

    if (llm_out.error.has_value()) {
      end_kind = "error";
      end_error = std::move(llm_out.error);
      (void)emitStepEnd(step);
      break;
    }

    const auto& acc = llm_out.acc;
    const auto& recorded_prefix_digest = llm_out.recorded_prefix_digest;

    const bool hit_max_tok = (acc.finishReason() == "max_tokens" || acc.finishReason() == "length");
    auto blocks = acc.assembledBlocks();
    // 命中 max_tokens 时丢弃可能截断的未完整工具调用，避免执行半截参数
    if (hit_max_tok) {
      std::erase_if(blocks, [](const llm::ContentBlock& b) {
        return b.type == llm::ContentBlock::Type::ToolCall;
      });
    }

    llm::Message assist_msg;
    assist_msg.role = llm::Message::Role::Assistant;
    assist_msg.source = {{"kind", "model"}, {"provider", sel.provider}, {"model", sel.model}};
    if (!recorded_prefix_digest.empty()) {
      assist_msg.source["prefixDigest"] = recorded_prefix_digest;
    }
    assist_msg.content = blocks;
    if (!assist_msg.content.empty()) {
      compat::SessionEvent am{"assistant/message", 0, nowMs(),
                              {{"turn", turn},
                               {"step", step},
                               {"message", llm::messageToJson(assist_msg)},
                               {"stream", acc.compactRecordsJson()}}};
      am.surface_op = true;
      if (acc.usage().has_value()) am.data["usage"] = llm::usageToJson(*acc.usage());
      if (auto r = appendEvent(std::move(am)); !r) return r.error();
      // 成功写入 assistant/message 即开始新的 overflow/cut 恢复序列（与 idle 重置并行）。
      overflow_recoveries_.store(0, std::memory_order_release);
    } else if (hit_max_tok) {
      if (auto r = appendEvent({"assistant/attempt", 0, nowMs(),
                                {{"turn", turn}, {"step", step}, {"stream", acc.compactRecordsJson()}}});
          !r) {
        return r.error();
      }
    }

    if (hit_max_tok) {
      // max-tokens 记为粘性结束原因，但不直接结束 turn；仍可被 next-step 插话或 turn-stopping 续接
      max_tokens_sticky = true;
      goal_armed_.store(false, std::memory_order_release);
    }

    std::vector<llm::ContentBlock> tool_calls;
    for (const auto& b : blocks) {
      if (b.type == llm::ContentBlock::Type::ToolCall) tool_calls.push_back(b);
    }

    if (tool_calls.empty()) {
      const bool can_continue_step = (max_steps <= 0 || step < max_steps);
      if (!turn_stop.stop_requested() && can_continue_step) {
        InboxClaimResult step_claim;
        {
          std::scoped_lock lk(mu_);
          step_claim = inbox_.claimNextStepWithEvents(nowMs());
        }
        if (!step_claim.events.empty()) {
          if (auto sr = appendEventBatch(std::move(step_claim.events)); !sr) {
            {
              std::scoped_lock lk(mu_);
              inbox_.undoUnpersistedClaims();
            }
            return sr.error();
          }
        }
        pending_user_msgs = std::move(step_claim.messages);
        if (pending_user_msgs.empty() && bus_) {
          TurnStoppingContext stop_ctx{step_ctx.session, turn, step, acc.finishReason(), {}};
          bus_->runWaterfall<TurnStoppingContext>(stop_ctx, [](TurnStoppingContext&) {});
          for (auto& cm : stop_ctx.continuation_messages) {
            if (cm.id.empty()) cm.id = "msg-" + crypto::randomUuidV4();
            if (!cm.source.is_object()) cm.source = {{"kind", "injected-context"}};
            pending_user_msgs.push_back(std::move(cm));
          }
        }
      }
      if (auto sr = emitStepEnd(step); !sr) return sr.error();
      if (!pending_user_msgs.empty()) continue;
      // 粘性 max-tokens 优先于后续正常完成；无后续输入时才真正结束本轮
      end_kind = max_tokens_sticky ? "max-tokens" : "completed";
      break;
    }

    ApprovalCallback approve_copy;
    SessionWorldResolver w_resolver;
    std::shared_ptr<IExecutionWorld> w_fixed;
    {
      std::scoped_lock lk(mu_);
      approve_copy = approval_cb_;
      w_resolver = options_.world_resolver;
      w_fixed = options_.world;
    }

    const SessionRef sref = makeSessionRef();
    const auto ptc_rt = tools_ ? tools_->ptcRuntime() : nullptr;
    BatchExecutionEnv batch_env;
    batch_env.session = sref;
    batch_env.preset = act_ctx.preset;
    batch_env.execution_mode = resolved_preset.execution_mode;
    batch_env.tool_filter = merged_filter;
    batch_env.turn = turn;
    batch_env.step = step;
    batch_env.plan_entered = plan_entered_.load(std::memory_order_acquire);
    batch_env.is_direct_human_turn = is_direct_human_turn_.load(std::memory_order_acquire);
    batch_env.consecutive_goal_rounds = consecutive_goal_rounds_.load(std::memory_order_acquire);
    batch_env.model_supports_images = act_ctx.model_supports_images;
    batch_env.team_mode = act_ctx.team_mode;
    batch_env.loaded_skills = act_ctx.loaded_skills;
    batch_env.loaded_mcp_tools = act_ctx.loaded_mcp_tools;
    batch_env.sandbox_mode = opts_snap.sandbox_mode;
    batch_env.approval_policy = opts_snap.approval_policy;
    batch_env.auto_session = (permissionPreset() == "auto");
    batch_env.pin_approval_never = opts_snap.pin_approval_never;
    batch_env.dsh_home = dsh_home;
    bool has_pending_user_steer = false;
    {
      std::scoped_lock lk(mu_);
      for (const auto& m : inbox_.nextStepQueue()) {
        if (m.source.is_object() && m.source.value("kind", std::string{}) == "steering") {
          has_pending_user_steer = true;
          break;
        }
      }
    }
    std::stop_token step_steer_tok;
    {
      std::scoped_lock lk(cancel_mu_);
      step_steer_src_ = std::stop_source{};
      if (has_pending_user_steer) step_steer_src_.request_stop();
      step_steer_tok = step_steer_src_.get_token();
    }

    batch_env.context_gov = opts_snap.context_gov;
    batch_env.turn_stop = turn_stop;
    batch_env.steer_stop = std::move(step_steer_tok);
    batch_env.ptc_state_owner = ptc_state_owner_;
    batch_env.tools = tools_.get();
    batch_env.ptc_runtime = ptc_rt.get();
    batch_env.bus = bus_.get();
    batch_env.attachments = attachments_;
    batch_env.repeat_reminder = &repeat_reminder_;
    batch_env.interaction = opts_snap.interaction_gate;
    batch_env.approval_cb = std::move(approve_copy);
    batch_env.resolve_world = [w_resolver, w_fixed, sref]() -> std::shared_ptr<IExecutionWorld> {
      return w_resolver ? w_resolver(sref.session_id, sref.workspace_uri) : w_fixed;
    };
    batch_env.host_denial = [this](std::optional<std::string_view> host_id) {
      return execHostDenial(host_id);
    };
    batch_env.read_session_events = [this]() -> std::vector<compat::SessionEvent> {
      return eventsSnapshot();
    };
    batch_env.append_event = [this](compat::SessionEvent ev) -> Result<compat::SessionSeq> {
      auto r = appendEventBatch({std::move(ev)});
      if (!r) return r.error();
      return r.value().front();
    };
    batch_env.emit_stream = [this](const StreamUpdate& u) { emit(u); };

    auto batch_res = executeToolBatch(tool_calls, batch_env);
    if (!batch_res) return batch_res.error();
    if (batch_res.value().aborted) end_kind = "aborted";
    if (batch_res.value().conclude_turn) concluded_by_tool = true;
    // 承接批内工具（如 exit_plan_mode 批准）产生的延迟 Plan 意图：不发叙述消息，下一步 pre-step 自动提交
    if (batch_res.value().next_plan_mode.has_value()) {
      const bool target_plan = *batch_res.value().next_plan_mode;
      if (target_plan) {
        plan_entered_.store(true, std::memory_order_release);
      }
      std::scoped_lock lk(mu_);
      pending_plan_intent_ = std::make_pair(target_plan, false);
    }

    // 先认领持久化 next-step 收件箱并落盘 claim splice，再追加工具延迟上下文直接进入下一步
    if (!turn_stop.stop_requested() && !concluded_by_tool && end_kind != "aborted") {
      InboxClaimResult step_claim;
      {
        std::scoped_lock lk(mu_);
        step_claim = inbox_.claimNextStepWithEvents(nowMs());
      }
      if (!step_claim.events.empty()) {
        if (auto sr = appendEventBatch(std::move(step_claim.events)); !sr) {
          {
            std::scoped_lock lk(mu_);
            inbox_.undoUnpersistedClaims();
          }
          return sr.error();
        }
      }
      pending_user_msgs = std::move(step_claim.messages);
      for (auto& dm : batch_res.value().deferred_messages) {
        if (dm.id.empty()) dm.id = "msg-" + crypto::randomUuidV4();
        dm.role = llm::Message::Role::User;
        if (!dm.source.is_object()) dm.source = {{"kind", "injected-context"}};
        pending_user_msgs.push_back(std::move(dm));
      }
    }
    if (auto sr = emitStepEnd(step); !sr) return sr.error();
    // max-tokens 粘性：后续步骤即使以工具结论正常收尾，本轮结束原因仍为 max-tokens
    if (concluded_by_tool && end_kind != "aborted" && max_tokens_sticky) end_kind = "max-tokens";
    if (end_kind == "aborted" || concluded_by_tool) break;
  }

  // catch/turn 收尾：turn/end 之前归还尚未进入 step 的认领消息（保持原顺序回到 next-turn 队首）
  if (auto rr = returnPendingInboxClaims(); !rr) return rr.error();

  AgentCancelCause end_cancel;
  {
    std::scoped_lock lk(cancel_mu_);
    end_cancel = cancel_cause_;
  }
  if (auto ch_ev = ws_changes.buildTurnChangesEvent(turn, nowMs(), turn_stop); ch_ev.has_value()) {
    (void)appendEvent(std::move(*ch_ev));
  }

  nlohmann::json reason_obj = buildTurnEndReasonJson(end_kind, end_cancel, end_error);

  if (auto r = appendEvent({"turn/end", 0, nowMs(), {{"turn", turn}, {"reason", std::move(reason_obj)}}}); !r) {
    return r.error();
  }
  turn_closed_cleanly = true;
  {
    // turn/end 落盘后同步 inbox 投影：pending claim 结算，仅 interrupted 保留为待恢复 claim
    std::scoped_lock lk(mu_);
    inbox_.markTurnEnded(end_kind);
  }
  flushPendingPlanIntentIfSafe();

  StreamUpdate done_u;
  done_u.kind = StreamUpdate::Kind::TurnEnded;
  done_u.turn = turn;
  done_u.text = end_kind;
  done_u.error = end_error;
  emit(std::move(done_u));

  if (end_error.has_value()) return *end_error;
  return concluded_by_tool;
}

}  // namespace dsh::agent
