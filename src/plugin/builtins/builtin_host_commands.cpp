#include "plugin/builtins/builtin_host_commands.h"

#include "agent/agent_loop.h"
#include "agent/execution_world.h"
#include "agent/goal_state.h"
#include "agent/preset_registry.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "compat/session_export.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

namespace {

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

std::string toLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

bool isPlanOffArg(std::string_view raw) {
  const std::string low = toLowerAscii(trimAscii(raw));
  return low == "off" || low == "exit" || low == "quit" || low == "disable" ||
         raw == "关闭" || raw == "退出";
}

std::optional<std::string> parsePermissionPresetArg(std::string_view raw) {
  const std::string low = toLowerAscii(trimAscii(raw));
  if (low == "read-only" || low == "readonly") return std::string("read-only");
  if (low == "workspace-write" || low == "default") return std::string("workspace-write");
  if (low == "auto") return std::string("auto");
  if (low == "danger-full-access" || low == "full-access" || low == "bypasspermissions") {
    return std::string("danger-full-access");
  }
  return std::nullopt;
}

std::shared_ptr<agent::AgentLoop> findLiveLoop(
    const std::weak_ptr<agent::SessionManager>& weak_smgr,
    std::string_view session_id) {
  if (session_id.empty()) return nullptr;
  if (auto smgr = weak_smgr.lock()) {
    return smgr->findLiveSession(session_id);
  }
  return nullptr;
}

// /goal <objective> | pause | resume | clear | edit <objective>
Result<agent::SlashCommandOutcome> handleGoalCommand(
    const std::weak_ptr<agent::SessionManager>& weak_smgr,
    const agent::SlashCommandInvocation& inv) {
  const std::string args = trimAscii(inv.raw_args);
  auto smgr = weak_smgr.lock();
  auto loop = findLiveLoop(weak_smgr, inv.session.session_id);

  if (args.empty()) {
    std::optional<agent::GoalRecord> cur;
    if (loop) {
      cur = loop->withEventsRead([](const auto& evs) { return agent::reconstructActiveGoal(evs); });
    } else if (smgr && !inv.session.session_id.empty()) {
      cur = agent::reconstructActiveGoal(smgr->readKnownSessionEvents(inv.session.session_id));
    }
    if (!cur.has_value()) {
      return agent::SlashCommandOutcome{
          agent::SlashCommandOutcome::Kind::HandledLocally,
          "No active goal. Usage: /goal <objective> | pause | resume | clear",
      };
    }
    return agent::SlashCommandOutcome{
        agent::SlashCommandOutcome::Kind::HandledLocally,
        "Current goal [" + cur->id + "] (" + cur->status + ", round " +
            std::to_string(cur->rounds_used) + "/" + std::to_string(cur->max_rounds) +
            "): " + cur->objective,
    };
  }

  if (!loop) {
    return Error::make(ErrorDomain::Internal, "SESSION_NOT_LIVE",
                       "No live session attached to execute /goal.");
  }

  const std::string low = toLowerAscii(args);
  if (low == "pause" || low == "resume" || low == "clear") {
    std::string err_msg;
    auto mut = loop->mutateGoalEvent([&](const std::optional<agent::GoalRecord>& cur)
                                         -> std::optional<std::pair<int64_t, nlohmann::json>> {
      if (!cur.has_value()) {
        err_msg = "No active goal in this session.";
        return std::nullopt;
      }
      const int64_t ts = std::max(cur->updated_at_ms, nowEpochMs());
      agent::GoalRecord next = *cur;
      ++next.revision;
      next.updated_at_ms = ts;
      if (low == "clear") {
        return std::make_pair(ts, agent::buildGoalClearData(next, ts));
      }
      if (low == "pause") {
        if (cur->status != "active") {
          err_msg = "Cannot pause goal from status '" + cur->status + "'.";
          return std::nullopt;
        }
        next.status = "paused";
        return std::make_pair(ts, agent::buildGoalChangeSnapshotData("pause", next, ts));
      }
      if (cur->rounds_used >= cur->max_rounds) {
        err_msg = "Goal has reached its max round limit (" + std::to_string(cur->max_rounds) + ").";
        return std::nullopt;
      }
      next.status = "active";
      next.blocked_code.clear();
      next.blocked_message.clear();
      return std::make_pair(ts, agent::buildGoalChangeSnapshotData("resume", next, ts));
    });
    if (!mut) return mut.error();
    if (!err_msg.empty()) return Error::make(ErrorDomain::Tool, "GOAL_COMMAND_REJECTED", err_msg);
    const std::string msg = (low == "pause") ? "Goal paused." : ((low == "resume") ? "Goal resumed." : "Goal cleared.");
    return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::HandledLocally, msg};
  }

  if (low.starts_with("edit ")) {
    const std::string next_obj = trimAscii(args.substr(5));
    if (next_obj.empty()) {
      return Error::make(ErrorDomain::Tool, "INVALID_GOAL", "Goal objective cannot be empty.");
    }
    std::string err_msg;
    auto mut = loop->mutateGoalEvent([&](const std::optional<agent::GoalRecord>& cur)
                                         -> std::optional<std::pair<int64_t, nlohmann::json>> {
      if (!cur.has_value()) {
        err_msg = "No active goal to edit.";
        return std::nullopt;
      }
      const int64_t ts = std::max(cur->updated_at_ms, nowEpochMs());
      agent::GoalRecord next = *cur;
      next.objective = next_obj;
      ++next.revision;
      next.updated_at_ms = ts;
      return std::make_pair(ts, agent::buildGoalChangeSnapshotData("edit", next, ts));
    });
    if (!mut) return mut.error();
    if (!err_msg.empty()) return Error::make(ErrorDomain::Tool, "GOAL_COMMAND_REJECTED", err_msg);
    return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::HandledLocally,
                                      "Goal updated: " + next_obj};
  }

  // 新建长期目标（存在未完成旧目标时先落盘 clear 墓碑），并武装自动推进后提交首轮提示词
  auto mut = loop->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
    int64_t ts = nowEpochMs();
    if (cur.has_value()) ts = std::max(ts, cur->updated_at_ms);
    std::vector<compat::SessionEvent> batch;
    if (cur.has_value() && cur->status != "completed" && cur->status != "complete" &&
        cur->status != "cancelled") {
      agent::GoalRecord clearing = *cur;
      ++clearing.revision;
      batch.push_back({"goal/change", 0, ts, agent::buildGoalClearData(clearing, ts)});
    }
    agent::GoalRecord g;
    do {
      g.id = "goal-" + crypto::randomUuidV4().substr(0, 8);
    } while (cur.has_value() && cur->id == g.id);
    g.objective = args;
    g.status = "active";
    g.max_rounds = agent::kDefaultMaxGoalRounds;
    g.revision = 1;
    g.created_at_ms = ts;
    g.updated_at_ms = ts;
    batch.push_back({"goal/change", 0, ts, agent::buildGoalChangeSnapshotData("create", g, ts)});
    return batch;
  });
  if (!mut) return mut.error();
  loop->setGoalArmed(true);
  return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::SubmitPrompt, args};
}

// /plan [off | <message>]
Result<agent::SlashCommandOutcome> handlePlanCommand(
    const std::weak_ptr<agent::SessionManager>& weak_smgr,
    const agent::SlashCommandInvocation& inv) {
  auto loop = findLiveLoop(weak_smgr, inv.session.session_id);
  if (!loop) {
    return Error::make(ErrorDomain::Internal, "SESSION_NOT_LIVE",
                       "No live session attached to execute /plan.");
  }
  const std::string args = trimAscii(inv.raw_args);
  auto checkPlanAllowed = [&]() -> bool {
    const auto opts = loop->options();
    return agent::AgentPresetRegistry::shared()
        .resolveForSession(opts.preset, opts.selection.model)
        .allow_plan_mode;
  };

  if (args.empty()) {
    const bool next = !loop->planMode();
    if (next && !checkPlanAllowed()) {
      return Error::make(ErrorDomain::Tool, "PLAN_MODE_DISABLED",
                         "Plan mode is disabled in the current preset.");
    }
    loop->setPlanMode(next);
    return agent::SlashCommandOutcome{
        agent::SlashCommandOutcome::Kind::HandledLocally,
        next ? "Plan mode enabled." : "Plan mode disabled.",
    };
  }
  if (isPlanOffArg(args)) {
    loop->setPlanMode(false);
    return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::HandledLocally,
                                      "Plan mode disabled."};
  }
  if (!checkPlanAllowed()) {
    return Error::make(ErrorDomain::Tool, "PLAN_MODE_DISABLED",
                       "Plan mode is disabled in the current preset.");
  }
  loop->setPlanMode(true);
  return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::SubmitPrompt, args};
}

// /feedback <text>
Result<agent::SlashCommandOutcome> handleFeedbackCommand(
    const std::weak_ptr<agent::SessionManager>& weak_smgr,
    const agent::SlashCommandInvocation& inv) {
  const std::string note = utf::capUtf8Prefix(trimAscii(inv.raw_args), 8192);
  if (note.empty()) {
    return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::HandledLocally,
                                      "Usage: /feedback <text>"};
  }
  auto loop = findLiveLoop(weak_smgr, inv.session.session_id);
  if (!loop) {
    return Error::make(ErrorDomain::Internal, "SESSION_NOT_LIVE",
                       "No live session attached to record feedback.");
  }
  auto r = loop->appendDomainEvent("feedback/record", {{"text", note}});
  if (!r) return r.error();
  return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::HandledLocally,
                                    "Feedback recorded."};
}

// /compact [<focus>]
Result<agent::SlashCommandOutcome> handleCompactCommand(
    const std::weak_ptr<agent::SessionManager>& weak_smgr,
    const agent::SlashCommandInvocation& inv) {
  auto loop = findLiveLoop(weak_smgr, inv.session.session_id);
  if (!loop) {
    return Error::make(ErrorDomain::Internal, "SESSION_NOT_LIVE",
                       "No live session attached to compact.");
  }
  agent::CompactOptions opts;
  opts.focus_instructions = trimAscii(inv.raw_args);
  auto r = loop->compactHistoryWithOptions(opts);
  if (!r) return r.error();
  return agent::SlashCommandOutcome{
      agent::SlashCommandOutcome::Kind::HandledLocally,
      r.value() ? "Session context compacted." : "Nothing to compact yet.",
  };
}

// /permission [<preset>]
Result<agent::SlashCommandOutcome> handlePermissionCommand(
    const std::weak_ptr<agent::SessionManager>& weak_smgr,
    const agent::SlashCommandInvocation& inv) {
  auto loop = findLiveLoop(weak_smgr, inv.session.session_id);
  if (!loop) {
    return Error::make(ErrorDomain::Internal, "SESSION_NOT_LIVE",
                       "No live session attached to change permissions.");
  }
  const std::string args = trimAscii(inv.raw_args);
  if (args.empty()) {
    return agent::SlashCommandOutcome{
        agent::SlashCommandOutcome::Kind::HandledLocally,
        "Current permission preset: " + loop->permissionPreset() +
            " (available: read-only | workspace-write | auto | danger-full-access)",
    };
  }
  const auto parsed = parsePermissionPresetArg(args);
  if (!parsed.has_value()) {
    return Error::make(ErrorDomain::Tool, "INVALID_PERMISSION_PRESET",
                       "Invalid permission preset '" + args +
                           "'. Use: read-only | workspace-write | auto | danger-full-access");
  }
  loop->setPermissionPreset(*parsed);
  return agent::SlashCommandOutcome{
      agent::SlashCommandOutcome::Kind::HandledLocally,
      "Permission preset switched to: " + *parsed,
  };
}

// /export [<path>]（支持 .zip 归档与 .md / .json / .jsonl 文本导出）
Result<agent::SlashCommandOutcome> handleExportCommand(
    const std::weak_ptr<agent::SessionManager>& weak_smgr,
    const agent::SlashCommandInvocation& inv) {
  auto smgr = weak_smgr.lock();
  auto loop = findLiveLoop(weak_smgr, inv.session.session_id);

  compat::SessionHeader hdr;
  std::vector<compat::SessionEvent> evs;
  if (loop) {
    hdr = loop->sessionHeader();
    auto snap = loop->tryEventsSnapshot();
    if (!snap) return snap.error();
    evs = std::move(snap.value());
  } else if (smgr && !inv.session.session_id.empty()) {
    auto found_hdr = smgr->findKnownHeader(inv.session.session_id);
    if (!found_hdr.has_value()) {
      return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND",
                         "Session not found: " + inv.session.session_id);
    }
    hdr = std::move(*found_hdr);
    evs = smgr->readKnownSessionEvents(inv.session.session_id);
  } else {
    return Error::make(ErrorDomain::Internal, "SESSION_NOT_AVAILABLE",
                       "No session available for /export.");
  }

  std::filesystem::path base_dir;
  if (!inv.session.workspace_uri.empty() && inv.session.workspace_uri.find("://") == std::string::npos) {
    base_dir = std::filesystem::path(utf::utf8ToWide(inv.session.workspace_uri));
  } else {
    std::error_code ec;
    base_dir = std::filesystem::current_path(ec);
  }

  const std::string raw_path = trimAscii(inv.raw_args);
  std::filesystem::path dst_path;
  if (raw_path.empty()) {
    dst_path = base_dir / utf::utf8ToWide(compat::sessionArchiveZipFilename(hdr.id));
  } else {
    dst_path = std::filesystem::path(utf::utf8ToWide(raw_path));
    if (dst_path.is_relative() && !base_dir.empty()) {
      dst_path = base_dir / dst_path;
    }
  }

  const std::string ext = toLowerAscii(utf::wideToUtf8(dst_path.extension().wstring()));
  if (ext == ".md" || ext == ".json" || ext == ".jsonl") {
    const compat::SessionExportFormat fmt =
        (ext == ".md") ? compat::SessionExportFormat::Markdown
                       : ((ext == ".json") ? compat::SessionExportFormat::Json
                                           : compat::SessionExportFormat::Jsonl);
    const std::string content = compat::exportSessionLog(hdr, evs, fmt);
    std::error_code ec;
    if (dst_path.has_parent_path()) std::filesystem::create_directories(dst_path.parent_path(), ec);
    std::ofstream out(compat::toNativeLongPath(dst_path), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return Error::make(ErrorDomain::Io, "EXPORT_OPEN_FAILED",
                         "Failed to open export file: " + utf::wideToUtf8(dst_path.wstring()));
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out.good()) {
      return Error::make(ErrorDomain::Io, "EXPORT_WRITE_FAILED",
                         "Failed to write export file: " + utf::wideToUtf8(dst_path.wstring()));
    }
    return agent::SlashCommandOutcome{
        agent::SlashCommandOutcome::Kind::HandledLocally,
        "Exported session to: " + utf::wideToUtf8(dst_path.wstring()),
    };
  }

  compat::AttachmentStore att_store(compat::resolveDshHome());
  compat::SessionArchiveExportInput in;
  in.root.header = std::move(hdr);
  in.root.events = std::move(evs);
  in.attachments = &att_store;
  if (smgr && !in.root.header.id.empty()) {
    for (const auto& sub : smgr->collectSubagentDescendants(in.root.header.id)) {
      auto sub_evs = smgr->readKnownSessionEvents(sub.header.id);
      if (!sub_evs.empty()) {
        in.subagents.push_back({sub.header, std::move(sub_evs)});
      }
    }
  }
  auto zres = compat::exportSessionArchiveZip(in, dst_path);
  if (!zres) return zres.error();
  const auto& st = zres.value();
  return agent::SlashCommandOutcome{
      agent::SlashCommandOutcome::Kind::HandledLocally,
      "Exported ZIP archive (" + std::to_string(st.session_count) + " session(s), " +
          std::to_string(st.media_count + st.file_count) + " attachment(s)) to: " +
          utf::wideToUtf8(dst_path.wstring()),
  };
}

}  // namespace

void registerBuiltinHostCommands(agent::SlashCommandRegistry& registry,
                                 std::shared_ptr<agent::SessionManager> session_mgr) {
  std::weak_ptr<agent::SessionManager> weak_smgr = std::move(session_mgr);

  auto reg = [&](agent::SlashCommandSpec spec, agent::SlashCommandHandler handler) {
    spec.plugin_id = "host";
    spec.builtin = true;
    registry.registerCommand(std::move(spec), std::move(handler));
  };

  reg({"goal", "", "设置或查看长期任务目标", "Set or view the goal for a long-running task",
       "/goal <objective> | pause | resume | clear", {"目标"}, true, true, true},
      [weak_smgr](const agent::SlashCommandInvocation& inv) { return handleGoalCommand(weak_smgr, inv); });

  reg({"plan", "", "进入或退出计划模式", "Enter or leave plan mode",
       "/plan [off | <message>]", {"计划"}, true, true, true},
      [weak_smgr](const agent::SlashCommandInvocation& inv) { return handlePlanCommand(weak_smgr, inv); });

  reg({"feedback", "", "发送关于当前会话的反馈", "Record feedback about this session",
       "/feedback [<text>]", {"反馈"}, true, false, true},
      [weak_smgr](const agent::SlashCommandInvocation& inv) { return handleFeedbackCommand(weak_smgr, inv); });

  reg({"compact", "", "压缩以上对话内容", "Compact older conversation history",
       "/compact [<focus>]", {"压缩"}, false, false, true},
      [weak_smgr](const agent::SlashCommandInvocation& inv) { return handleCompactCommand(weak_smgr, inv); });

  reg({"permission", "", "切换权限预设（沙箱模式与审批策略）",
       "Switch the permission preset (sandbox mode + approval policy)",
       "/permission [<preset>]", {"权限"}, true, false, true},
      [weak_smgr](const agent::SlashCommandInvocation& inv) { return handlePermissionCommand(weak_smgr, inv); });

  reg({"export", "", "将当前会话内容导出为 ZIP", "Download this Session log as a ZIP archive",
       "/export [<path>]", {"导出", "下载日志"}, false, false, true},
      [weak_smgr](const agent::SlashCommandInvocation& inv) { return handleExportCommand(weak_smgr, inv); });
}

}  // namespace dsh::plugin
