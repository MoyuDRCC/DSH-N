#include "exec/ssh/ssh_tools.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "exec/runtime/job_manager.h"
#include "exec/ssh/ssh_world.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/observed_files.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace dsh::exec::ssh {

namespace {

std::atomic<uint64_t> g_ssh_spill_seq{1};

std::string utf8TailSafe(std::string_view src, size_t max_bytes) {
  if (src.size() <= max_bytes) return std::string(src);
  if (max_bytes == 0) return {};
  size_t start = src.size() - max_bytes;
  while (start < src.size() && (static_cast<unsigned char>(src[start]) & 0xC0u) == 0x80u) {
    ++start;
  }
  return std::string(src.substr(start));
}

std::string capSshStreamOutput(const std::string& text,
                               std::string_view stream_name,
                               size_t max_bytes,
                               const std::filesystem::path& dsh_home) {
  if (text.size() <= max_bytes) return text;
  std::string tail = utf8TailSafe(text, max_bytes);
  std::error_code ec;
  std::filesystem::path dir = dsh_home.empty()
                                  ? (std::filesystem::temp_directory_path(ec) / "dsh-shell-output")
                                  : (dsh_home / "tmp" / "shell-output");
  std::filesystem::create_directories(dir, ec);
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const uint64_t seq = g_ssh_spill_seq.fetch_add(1, std::memory_order_relaxed);
  const std::filesystem::path spill_path =
      dir / ("ssh_" + std::string(stream_name) + "_" + std::to_string(now_ms) + "_" + std::to_string(seq) + ".log");
  std::ofstream ofs(spill_path, std::ios::binary | std::ios::trunc);
  if (ofs) {
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    ofs.close();
    tail += "\n[output truncated; full output: " + utf::wideToUtf8(spill_path.wstring()) + "]";
  } else {
    tail += "\n[output truncated]";
  }
  return tail;
}

Result<compat::SshHostProfile> requireAuthorizedHost(const compat::SshHostStore& store,
                                                     std::string_view host_id) {
  if (!compat::SshHostStore::isValidHostId(host_id)) {
    return Error::make(
        ErrorDomain::Sandbox,
        "SSH_INVALID_HOST_ID",
        "Parameter `host` must be a configured host id (never a raw user@ip address): " +
            std::string(host_id));
  }
  auto found = store.findById(host_id);
  if (!found.has_value() || !found->agent_tool_enabled) {
    return Error::make(
        ErrorDomain::Sandbox,
        "SSH_HOST_NOT_AUTHORIZED",
        "SSH host '" + std::string(host_id) +
            "' is not configured or not authorized for AI tool access. Enable it in Settings -> SSH.");
  }
  return *found;
}

std::string formatNumberedLines(std::string_view raw, int start_line) {
  if (raw.empty()) return "(empty file)";
  std::ostringstream out;
  int ln = std::max(1, start_line);
  size_t pos = 0;
  while (pos <= raw.size()) {
    const size_t nl = raw.find('\n', pos);
    const bool last = (nl == std::string_view::npos);
    const std::string_view seg = last ? raw.substr(pos) : raw.substr(pos, nl - pos);
    out << std::setw(6) << ln++ << "\t" << seg;
    if (last) break;
    out << "\n";
    pos = nl + 1;
  }
  return out.str();
}

// 1) ssh_list_hosts（只读、并发安全）
class SshListHostsTool final : public agent::ITool {
public:
  explicit SshListHostsTool(std::shared_ptr<compat::SshHostStore> store)
      : store_(std::move(store)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_list_hosts",
        "List authorized remote SSH hosts configured by the user (`id`, `host`, `port`, `user`, `default_remote_dir`, `read_only`).",
        {{"type", "object"}, {"properties", nlohmann::json::object()}},
    };
  }

  nlohmann::json outputSchema() const override {
    return {
        {"type", "array"},
        {"items", {{"type", "object"},
                   {"additionalProperties", false},
                   {"properties", {
                       {"id", {{"type", "string"}}},
                       {"title", {{"type", "string"}}},
                       {"host", {{"type", "string"}}},
                       {"port", {{"type", "integer"}}},
                       {"user", {{"type", "string"}}},
                       {"default_remote_dir", {{"type", "string"}}},
                       {"read_only", {{"type", "boolean"}}},
                       {"source", {{"type", "string"}}},
                   }},
                   {"required", nlohmann::json::array({"id", "host", "port", "read_only"})}}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  std::string promptGuidance() const override {
    return "When working with configured remote servers in a local session, call `ssh_list_hosts` first to inspect authorized `host` IDs, then use `ssh_exec`, `ssh_read_file`, `ssh_write_file`, `ssh_list_search`, `ssh_transfer`, `ssh_status`, `ssh_forward`, or `ssh_disconnect`.";
  }

  agent::ToolPresentation presentCall(const nlohmann::json&, std::string_view) const override {
    return {"generic", "列举远程主机", "SSH configured hosts", {}};
  }

  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    const auto hosts = store_->listAgentEnabled();
    nlohmann::json arr = nlohmann::json::array();
    std::ostringstream ss;
    for (const auto& h : hosts) {
      nlohmann::json item = {
          {"id", h.id},
          {"title", h.title},
          {"host", h.host},
          {"port", h.port},
          {"user", h.user},
          {"default_remote_dir", h.default_remote_dir},
          {"read_only", h.read_only},
          {"source", h.from_ssh_config ? "ssh_config" : "user_profile"},
      };
      ss << "- `" << h.id << "` (" << h.title << "): "
         << (h.user.empty() ? "" : (h.user + "@")) << h.host << ":" << h.port
         << (h.default_remote_dir.empty() ? "" : (" dir=" + h.default_remote_dir))
         << (h.read_only ? " [READ-ONLY]" : "") << "\n";
      arr.push_back(std::move(item));
    }
    if (hosts.empty()) ss << "(no authorized SSH hosts)\n";

    agent::ToolResult tr;
    tr.output = ss.str();
    tr.meta = nlohmann::json{{"hosts", arr}};
    if (ctx.for_program) tr.program_value = arr;
    return tr;
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
};

// 2) ssh_exec（变更类，无缝复用 BackgroundJobManager 与完成唤醒）
class SshExecTool final : public agent::ITool {
public:
  SshExecTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_exec",
        "Execute a POSIX shell command on an authorized remote SSH host.",
        {{"type", "object"},
         {"properties", {
             {"host", {{"type", "string"}, {"description", "Authorized SSH host id from `ssh_list_hosts`."}}},
             {"command", {{"type", "string"}, {"description", "Command to execute on the remote host."}}},
             {"description", {{"type", "string"}, {"description", "Concise summary of this remote command."}}},
             {"cwd", {{"type", "string"}, {"description", "Optional remote POSIX working directory."}}},
             {"timeout_ms", {{"type", "integer"}, {"description", "Foreground wait timeout in ms (default 120000)."}}},
             {"run_in_background", {{"type", "boolean"}, {"description", "Run asynchronously and return a job_id."}}},
         }},
         {"required", nlohmann::json::array({"host", "command"})}},
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string h = args.value("host", "");
    const std::string desc = args.value("description", args.value("command", ""));
    return {"terminal", "SSH [" + h + "]", utf::truncateUtf8Safe(desc, 96, "…"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string host_id = args.value("host", "");
    const std::string command = args.value("command", "");
    if (command.empty()) return {"Missing required `command`", true};

    auto prof = requireAuthorizedHost(*store_, host_id);
    if (!prof) return {prof.error().message, true};

    auto conn_res = pool_->acquire(host_id, ctx.interaction, ctx.stop);
    if (!conn_res) return {conn_res.error().message, true};
    const auto& conn = conn_res.value();

    const std::string default_dir =
        !prof->default_remote_dir.empty() ? prof->default_remote_dir : conn->remoteHomeDir();
    std::string raw_cwd = args.value("cwd", "");
    if (raw_cwd == "~") {
      raw_cwd = conn->remoteHomeDir();
    } else if (raw_cwd.starts_with("~/")) {
      raw_cwd = normalizeRemotePosixPath(raw_cwd.substr(2), conn->remoteHomeDir());
    }
    const std::string cwd = normalizeRemotePosixPath(raw_cwd, default_dir);
    const std::string desc = args.value("description", "SSH " + host_id + ": " + command);
    const bool run_bg = args.value("run_in_background", false);
    const auto limits = shellRuntimeLimits();
    const int64_t timeout_ms = std::clamp<int64_t>(
        args.value("timeout_ms", args.value("timeout", limits.default_timeout_ms)), 100, 600'000);

    // ssh_exec 不再直接 conn->spawnExecProcess 裸跑：与 bash/PTY 等共用同一会话沙箱策略与世界边界。
    // 当前会话为 SSH 世界时沿用其远端根，否则以该主机的 default_remote_dir 为 workspace 根。
    const agent::SandboxMode policy_mode =
        ctx.world ? ctx.world->sandboxMode() : agent::SandboxMode::WorkspaceWrite;
    std::string policy_root = default_dir;
    if (ctx.world && ctx.world->isRemote()) {
      if (const auto* remote = dynamic_cast<const SshWorld*>(ctx.world.get());
          remote != nullptr && remote->hostId() == host_id) {
        policy_root = remote->remoteRootPath();
      }
    }
    SshWorld policy_world(pool_, host_id, policy_root, policy_mode, ctx.interaction);
    agent::ProcessRequest preq;
    preq.command = command;
    preq.cwd = cwd;
    preq.timeout_ms = timeout_ms;
    auto spawned = policy_world.spawnProcess(preq, ctx.stop);
    if (!spawned) return {spawned.error().message, true};
    const auto& proc = spawned.value();

    const std::string job_cwd_label = "ssh://" + host_id + cwd;
    if (run_bg) {
      const std::string jid = BackgroundJobManager::shared().adoptProcess(
          ctx.session_id, command, desc, job_cwd_label, proc, 0, 0, "ssh");
      if (ctx.emit_session_event) {
        const std::string label = desc.empty() ? (host_id + ": " + utf::truncateUtf8Safe(command, 64, "…")) : desc;
        nlohmann::json ev = {
            {"jobId", jid},
            {"owner", ctx.session_id},
            {"kind", "ssh"},
            {"label", label},
            {"startedAt", nowEpochMs()},
        };
        if (!ctx.call_id.empty()) {
          ev["toolCall"] = {{"callId", ctx.call_id}, {"rootCallId", ctx.call_id}};
        }
        ctx.emit_session_event("job/registered", std::move(ev));
      }
      return {"Started remote SSH background job `" + jid + "` on `" + host_id + "` (" + cwd +
                  "). Use `job_output` or `job_kill` to manage it.",
              false,
              nlohmann::json{{"kind", "background"}, {"jobId", jid}, {"host", host_id}, {"cwd", cwd}}};
    }

    const bool finished = proc->waitForExit(timeout_ms, ctx.stop);
    if (!finished) {
      if (ctx.stop.stop_requested()) {
        proc->terminateTree();
        (void)proc->waitForExit(1500, {});
        return {"Remote SSH command cancelled.", true};
      }
      uint64_t out_cur = 0;
      uint64_t err_cur = 0;
      const std::string out_so_far =
          capSshStreamOutput(proc->stdoutBuffer().readDelta(out_cur), "stdout", limits.max_output_bytes, ctx.dsh_home);
      const std::string err_so_far =
          capSshStreamOutput(proc->stderrBuffer().readDelta(err_cur), "stderr", limits.max_output_bytes, ctx.dsh_home);
      const std::string jid = BackgroundJobManager::shared().adoptProcess(
          ctx.session_id, command, desc, job_cwd_label, proc, out_cur, err_cur, "ssh");
      if (ctx.emit_session_event) {
        const std::string label = desc.empty() ? (host_id + ": " + utf::truncateUtf8Safe(command, 64, "…")) : desc;
        nlohmann::json ev = {
            {"jobId", jid},
            {"owner", ctx.session_id},
            {"kind", "ssh"},
            {"label", label},
            {"startedAt", nowEpochMs()},
        };
        if (!ctx.call_id.empty()) {
          ev["toolCall"] = {{"callId", ctx.call_id}, {"rootCallId", ctx.call_id}};
        }
        ctx.emit_session_event("job/registered", std::move(ev));
      }
      std::ostringstream ss;
      ss << "Remote command exceeded " << timeout_ms << "ms and continues in background as `" << jid << "`.\n";
      if (!out_so_far.empty()) ss << "[stdout]\n" << out_so_far << "\n";
      if (!err_so_far.empty()) ss << "[stderr]\n" << err_so_far << "\n";
      return {ss.str(), false, nlohmann::json{{"kind", "promoted"}, {"jobId", jid}, {"host", host_id}}};
    }

    const int code = proc->exitCode();
    const std::string out_txt =
        capSshStreamOutput(proc->stdoutBuffer().readAll(), "stdout", limits.max_output_bytes, ctx.dsh_home);
    const std::string err_txt =
        capSshStreamOutput(proc->stderrBuffer().readAll(), "stderr", limits.max_output_bytes, ctx.dsh_home);
    std::string body = "[" + host_id + ":" + cwd + "]\n";
    if (out_txt.empty() && err_txt.empty()) {
      body += "(no output)";
    } else {
      if (!out_txt.empty()) body += out_txt;
      if (!err_txt.empty()) {
        if (body.back() != '\n') body.push_back('\n');
        body += "[stderr]\n" + err_txt;
      }
    }
    if (code != 0) {
      if (body.back() != '\n') body.push_back('\n');
      body += "[exit code: " + std::to_string(code) + "]";
    }
    return {std::move(body),
            false,
            nlohmann::json{{"host", host_id}, {"cwd", cwd}, {"exitCode", code}}};
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

// 3) ssh_read_file（只读、并发安全，登记跨世界 CAS 快照）
class SshReadFileTool final : public agent::ITool {
public:
  SshReadFileTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_read_file",
        "Read UTF-8 text lines from a file on an authorized remote SSH host via SFTP.",
        {{"type", "object"},
         {"properties", {
             {"host", {{"type", "string"}, {"description", "Authorized SSH host id."}}},
             {"remote_path", {{"type", "string"}, {"description", "Remote POSIX file path."}}},
             {"offset", {{"type", "integer"}, {"description", "1-based starting line number (default 1)."}}},
             {"limit", {{"type", "integer"}, {"description", "Maximum number of lines to return."}}},
         }},
         {"required", nlohmann::json::array({"host", "remote_path"})}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string h = args.value("host", "");
    const std::string p = args.value("remote_path", "");
    return {"read", "SSH 读取 [" + h + "]", p, p};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string host_id = args.value("host", "");
    const std::string rpath = args.value("remote_path", "");
    auto prof = requireAuthorizedHost(*store_, host_id);
    if (!prof) return {prof.error().message, true};

    SshWorld remote_world(pool_, host_id, "/", agent::SandboxMode::DangerFullAccess, ctx.interaction);
    const std::string base_dir = !prof->default_remote_dir.empty() ? prof->default_remote_dir : "/";
    agent::FsReadRequest req;
    req.path = normalizeRemotePosixPath(rpath, base_dir);
    req.start_line = std::max(1, args.value("offset", 1));
    const int lim = args.value("limit", 0);
    req.end_line = lim > 0 ? (req.start_line + lim - 1) : 0;
    req.session_id = ctx.session_id;

    auto res = remote_world.readFile(req);
    if (!res) return {res.error().message, true};

    std::string formatted = formatNumberedLines(res->content, req.start_line);
    return {std::move(formatted),
            false,
            nlohmann::json{{"host", host_id}, {"path", res->resolved_path}, {"totalLines", res->total_lines}}};
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

// 4) ssh_write_file（变更类，支持整篇原子写入或 target/replacement 替换，强制 CAS 与只读门禁）
class SshWriteFileTool final : public agent::ITool {
public:
  SshWriteFileTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_write_file",
        "Atomically write or edit a file on an authorized remote SSH host via SFTP (requires prior `ssh_read_file` when modifying an existing file).",
        {{"type", "object"},
         {"properties", {
             {"host", {{"type", "string"}, {"description", "Authorized SSH host id."}}},
             {"remote_path", {{"type", "string"}, {"description", "Remote POSIX file path."}}},
             {"content", {{"type", "string"}, {"description", "Full file content for atomic write mode."}}},
             {"target", {{"type", "string"}, {"description", "Exact snippet to replace (edit mode)."}}},
             {"replacement", {{"type", "string"}, {"description", "Replacement snippet (edit mode)."}}},
             {"replace_all", {{"type", "boolean"}, {"description", "Replace all occurrences in edit mode."}}},
         }},
         {"required", nlohmann::json::array({"host", "remote_path"})}},
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string h = args.value("host", "");
    const std::string p = args.value("remote_path", "");
    return {"edit", "SSH 写入 [" + h + "]", p, p};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string host_id = args.value("host", "");
    const std::string rpath = args.value("remote_path", "");
    auto prof = requireAuthorizedHost(*store_, host_id);
    if (!prof) return {prof.error().message, true};

    SshWorld remote_world(pool_, host_id, "/", agent::SandboxMode::DangerFullAccess, ctx.interaction);
    const std::string base_dir = !prof->default_remote_dir.empty() ? prof->default_remote_dir : "/";
    const std::string resolved_req_path = normalizeRemotePosixPath(rpath, base_dir);

    if (args.contains("target") && args["target"].is_string()) {
      agent::FsEditRequest ereq;
      ereq.path = resolved_req_path;
      ereq.target = args["target"].get<std::string>();
      ereq.replacement = args.value("replacement", "");
      ereq.replace_all = args.value("replace_all", false);
      ereq.session_id = ctx.session_id;
      auto eres = remote_world.editFile(ereq);
      if (!eres) return {eres.error().message, true};
      return {"Edited " + host_id + ":" + eres->resolved_path + " (" +
                  std::to_string(eres->replacements) + " replacement(s))\n" + eres->unified_diff,
              false,
              nlohmann::json{{"host", host_id}, {"path", eres->resolved_path}, {"diff", eres->unified_diff}}};
    }

    if (!args.contains("content") || !args["content"].is_string()) {
      return {"Provide either `content` (full write) or `target` + `replacement` (exact edit).", true};
    }
    agent::FsWriteRequest wreq;
    wreq.path = resolved_req_path;
    wreq.content = args["content"].get<std::string>();
    wreq.session_id = ctx.session_id;
    auto wres = remote_world.writeFile(wreq);
    if (!wres) return {wres.error().message, true};
    return {"Wrote " + std::to_string(wreq.content.size()) + " bytes to " + host_id + ":" + *wres,
            false,
            nlohmann::json{{"host", host_id}, {"path", *wres}}};
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

// 5) ssh_list_search（只读、并发安全：SFTP 目录列举与远端 rg/grep/find 搜索）
class SshListSearchTool final : public agent::ITool {
public:
  SshListSearchTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_list_search",
        "List a remote directory via SFTP (`mode: \"list\"`) or search remote files (`mode: \"grep\" | \"glob\"`).",
        {{"type", "object"},
         {"properties", {
             {"host", {{"type", "string"}, {"description", "Authorized SSH host id."}}},
             {"mode", {{"type", "string"}, {"enum", nlohmann::json::array({"list", "grep", "glob"})}}},
             {"remote_path", {{"type", "string"}, {"description", "Remote directory path."}}},
             {"pattern", {{"type", "string"}, {"description", "Regex/literal or glob pattern for grep/glob modes."}}},
             {"case_sensitive", {{"type", "boolean"}}},
             {"max_results", {{"type", "integer"}}},
         }},
         {"required", nlohmann::json::array({"host"})}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string h = args.value("host", "");
    const std::string m = args.value("mode", "list");
    return {"generic", "SSH 检索 [" + h + "]", m + " " + args.value("remote_path", ""), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string host_id = args.value("host", "");
    auto prof = requireAuthorizedHost(*store_, host_id);
    if (!prof) return {prof.error().message, true};

    const std::string mode = args.value("mode", "list");
    const std::string base_dir = !prof->default_remote_dir.empty() ? prof->default_remote_dir : "/";
    const std::string rpath = normalizeRemotePosixPath(args.value("remote_path", ""), base_dir);
    SshWorld remote_world(pool_, host_id, "/", agent::SandboxMode::DangerFullAccess, ctx.interaction);

    if (mode == "list") {
      auto entries = remote_world.listDir(rpath);
      if (!entries) return {entries.error().message, true};
      std::ostringstream ss;
      for (const auto& e : entries.value()) {
        ss << (e.is_dir ? "[DIR]  " : "[FILE] ") << e.name;
        if (!e.is_dir) ss << " (" << e.size_bytes << " B)";
        ss << "\n";
      }
      if (entries->empty()) ss << "(empty directory)\n";
      return {ss.str(), false, nlohmann::json{{"host", host_id}, {"count", entries->size()}}};
    }

    const std::string pat = args.value("pattern", "");
    if (pat.empty()) return {"`pattern` is required when mode is 'grep' or 'glob'", true};
    agent::SearchRequest sreq;
    sreq.pattern = pat;
    sreq.sub_path = rpath;
    sreq.is_glob = (mode == "glob");
    sreq.case_sensitive = args.value("case_sensitive", true);
    sreq.max_results = static_cast<size_t>(std::clamp(args.value("max_results", 200), 1, 1000));
    auto matches = remote_world.searchFiles(sreq, ctx.stop);
    if (!matches) return {matches.error().message, true};

    std::ostringstream ss;
    for (const auto& m : matches.value()) {
      if (sreq.is_glob) {
        ss << m.path << "\n";
      } else {
        ss << m.path << ":" << m.line << ": " << m.snippet << "\n";
      }
    }
    if (matches->empty()) ss << "(no matches)\n";
    return {ss.str(), false, nlohmann::json{{"host", host_id}, {"count", matches->size()}}};
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

// 6) ssh_transfer（变更类：64 KiB 流式上传/下载，严格遵循沙箱边界、CAS 与只读主机锁）
class SshTransferTool final : public agent::ITool {
public:
  SshTransferTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_transfer",
        "Stream upload or download a file in 64 KiB chunks between the current workspace (`local_path`) and an authorized remote SSH host (`remote_path`).",
        {{"type", "object"},
         {"properties", {
             {"host", {{"type", "string"}, {"description", "Authorized SSH host id."}}},
             {"direction", {{"type", "string"}, {"enum", nlohmann::json::array({"upload", "download"})}}},
             {"local_path", {{"type", "string"}, {"description", "Path inside current session workspace."}}},
             {"remote_path", {{"type", "string"}, {"description", "Remote POSIX file path."}}},
         }},
         {"required", nlohmann::json::array({"host", "direction", "local_path", "remote_path"})}},
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string h = args.value("host", "");
    const std::string dir = args.value("direction", "upload");
    return {"edit", "SSH 传输 [" + h + "]",
            dir + ": " + args.value("local_path", "") + " <-> " + args.value("remote_path", ""), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!ctx.world) return {"Active session execution world is unavailable", true};
    const std::string host_id = args.value("host", "");
    const std::string direction = args.value("direction", "");
    const std::string local_raw = args.value("local_path", "");
    const std::string remote_raw = args.value("remote_path", "");

    auto prof = requireAuthorizedHost(*store_, host_id);
    if (!prof) return {prof.error().message, true};

    auto conn_res = pool_->acquire(host_id, ctx.interaction, ctx.stop);
    if (!conn_res) return {conn_res.error().message, true};
    const auto& conn = conn_res.value();

    const std::string base_dir =
        !prof->default_remote_dir.empty() ? prof->default_remote_dir : conn->remoteHomeDir();
    const std::string remote_norm = normalizeRemotePosixPath(remote_raw, base_dir);

    if (direction == "upload") {
      if (ctx.world->isRemote()) {
        // 当前工作区亦为远端时通过流式管道转发
        agent::FsReadRequest rreq;
        rreq.path = local_raw;
        rreq.max_bytes = 64u * 1024u * 1024u;
        auto rd = ctx.world->readFile(rreq);
        if (!rd) return {rd.error().message, true};
        if (auto wr = conn->sftpWriteAtomic(remote_norm, rd->content, true, ctx.stop); !wr) {
          return {wr.error().message, true};
        }
        return {"Uploaded " + std::to_string(rd->content.size()) + " bytes to " + host_id + ":" + remote_norm,
                false};
      }

      auto local_p = ctx.world->resolveWorkspacePath(local_raw, false);
      if (!local_p) return {local_p.error().message, true};
      std::ifstream in(compat::toNativeLongPath(*local_p), std::ios::binary);
      if (!in.is_open()) return {"Local file not found: " + local_raw, true};

      auto uploaded = conn->sftpUploadStream(
          remote_norm,
          true,
          [&](std::span<uint8_t> dst) -> Result<size_t> {
            in.read(reinterpret_cast<char*>(dst.data()), static_cast<std::streamsize>(dst.size()));
            return static_cast<size_t>(in.gcount());
          },
          ctx.stop);
      if (!uploaded) return {uploaded.error().message, true};
      return {"Uploaded " + std::to_string(*uploaded) + " bytes from " +
                  utf::wideToUtf8(local_p->wstring()) + " to " + host_id + ":" + remote_norm,
              false,
              nlohmann::json{{"host", host_id}, {"direction", "upload"}, {"bytes", *uploaded}}};
    }

    if (direction == "download") {
      if (ctx.world->isRemote()) {
        bool trunc = false;
        auto bytes = conn->sftpReadBytes(remote_norm, 64u * 1024u * 1024u, trunc, ctx.stop);
        if (!bytes) return {bytes.error().message, true};
        agent::FsWriteRequest wreq{local_raw, std::move(*bytes), true, ctx.session_id};
        auto wr = ctx.world->writeFile(wreq);
        if (!wr) return {wr.error().message, true};
        return {"Downloaded file to " + *wr, false};
      }

      auto local_p = ctx.world->resolveWorkspacePath(local_raw, true);
      if (!local_p) return {local_p.error().message, true};
      if (auto vw = ObservedFileTracker::shared().verifyForWrite(ctx.session_id, *local_p); !vw) {
        return {vw.error().message, true};
      }

      std::error_code ec;
      std::filesystem::create_directories(local_p->parent_path(), ec);
      const std::filesystem::path tmp_local =
          local_p->wstring() + L".dsh-dl-" + utf::utf8ToWide(crypto::randomUuidV4());
      std::ofstream out(compat::toNativeLongPath(tmp_local), std::ios::binary | std::ios::trunc);
      if (!out.is_open()) return {"Cannot create local destination file: " + local_raw, true};

      auto dl = conn->sftpDownloadStream(
          remote_norm,
          [&](std::span<const uint8_t> chunk) -> Result<void> {
            out.write(reinterpret_cast<const char*>(chunk.data()),
                      static_cast<std::streamsize>(chunk.size()));
            if (!out) {
              return Error::make(ErrorDomain::Io, "LOCAL_WRITE_FAILED", "Local disk write failed");
            }
            return {};
          },
          ctx.stop);
      out.close();
      if (!dl) {
        std::filesystem::remove(compat::toNativeLongPath(tmp_local), ec);
        return {dl.error().message, true};
      }
      std::filesystem::rename(compat::toNativeLongPath(tmp_local),
                              compat::toNativeLongPath(*local_p), ec);
      if (ec) {
        std::filesystem::copy_file(compat::toNativeLongPath(tmp_local),
                                   compat::toNativeLongPath(*local_p),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        std::error_code rm_ec;
        std::filesystem::remove(compat::toNativeLongPath(tmp_local), rm_ec);
        if (ec) return {"Failed to commit downloaded local file: " + local_raw, true};
      }
      ObservedFileTracker::shared().recordObservation(ctx.session_id, *local_p);
      return {"Downloaded " + std::to_string(*dl) + " bytes from " + host_id + ":" + remote_norm +
                  " to " + utf::wideToUtf8(local_p->wstring()),
              false,
              nlohmann::json{{"host", host_id}, {"direction", "download"}, {"bytes", *dl}}};
    }

    return {"`direction` must be 'upload' or 'download'", true};
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

// 7) ssh_status（只读、并发安全：查看连接池状态与端口转发，支持按需连通性探测）
class SshStatusTool final : public agent::ITool {
public:
  SshStatusTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_status",
        "Inspect active SSH connection states and local port forwards, or run a live handshake test on a specific authorized host (`test: true`).",
        {{"type", "object"},
         {"properties", {
             {"host", {{"type", "string"}, {"description", "Optional authorized SSH host id to filter or test."}}},
             {"test", {{"type", "boolean"}, {"description", "When true (requires `host`), perform a fresh SSH handshake & SFTP probe."}}},
         }}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string h = args.value("host", "");
    const bool do_test = args.value("test", false);
    if (do_test && !h.empty()) {
      return {"generic", "SSH 探测 [" + h + "]", "handshake & SFTP test", {}};
    }
    return {"generic", "SSH 连接状态", h.empty() ? "all hosts & forwards" : h, {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string host_id = args.value("host", "");
    const bool do_test = args.value("test", false);

    if (do_test) {
      if (host_id.empty()) return {"`host` is required when `test` is true.", true};
      auto prof = requireAuthorizedHost(*store_, host_id);
      if (!prof) return {prof.error().message, true};
      auto rep = pool_->testConnection(host_id, ctx.interaction, ctx.stop);
      if (!rep) return {rep.error().message, true};
      std::ostringstream ss;
      ss << "Connected to `" << host_id << "` (" << rep->resolved_endpoint << ") in "
         << rep->handshake_ms << " ms\n"
         << "fingerprint: " << rep->fingerprint << "\n"
         << "remote_home: " << rep->remote_home << "\n";
      if (!rep->remote_uname.empty()) ss << "uname: " << rep->remote_uname << "\n";
      nlohmann::json meta = {
          {"host", host_id},
          {"endpoint", rep->resolved_endpoint},
          {"handshakeMs", rep->handshake_ms},
          {"fingerprint", rep->fingerprint},
          {"remoteHome", rep->remote_home},
          {"remoteUname", rep->remote_uname},
      };
      agent::ToolResult tr{ss.str(), false, meta};
      if (ctx.for_program) tr.program_value = meta;
      return tr;
    }

    if (!host_id.empty()) {
      auto prof = requireAuthorizedHost(*store_, host_id);
      if (!prof) return {prof.error().message, true};
    }

    const auto authorized = store_->listAgentEnabled();
    const auto active = pool_->listActiveStates();
    const auto forwards = pool_->listForwards(host_id);

    nlohmann::json conn_arr = nlohmann::json::array();
    std::ostringstream ss;
    ss << "Connections:\n";
    for (const auto& h : authorized) {
      if (!host_id.empty() && h.id != host_id) continue;
      const SshActiveConnectionState* st = nullptr;
      for (const auto& a : active) {
        if (a.host_id == h.id) {
          st = &a;
          break;
        }
      }
      const bool online = (st != nullptr && st->healthy);
      ss << "- `" << h.id << "`: " << (online ? "online" : "offline");
      if (online) {
        ss << " (exec=" << st->active_execs << ", pty=" << st->active_ptys
           << ", forwards=" << st->active_forwards << ")";
      }
      ss << "\n";
      conn_arr.push_back({
          {"host", h.id},
          {"online", online},
          {"activeExecs", online ? st->active_execs : 0},
          {"activePtys", online ? st->active_ptys : 0},
          {"activeForwards", online ? st->active_forwards : 0},
      });
    }

    nlohmann::json fwd_arr = nlohmann::json::array();
    ss << "Port forwards:\n";
    if (forwards.empty()) {
      ss << "(none)\n";
    } else {
      for (const auto& f : forwards) {
        ss << "- `" << f.id << "` [" << f.host_id << "] " << f.local_host << ":" << f.local_port
           << " -> " << f.remote_host << ":" << f.remote_port
           << " (conns=" << f.active_connections << ")\n";
        fwd_arr.push_back({
            {"id", f.id},
            {"host", f.host_id},
            {"localHost", f.local_host},
            {"localPort", f.local_port},
            {"remoteHost", f.remote_host},
            {"remotePort", f.remote_port},
            {"activeConnections", f.active_connections},
        });
      }
    }

    nlohmann::json meta = {{"connections", conn_arr}, {"forwards", fwd_arr}};
    agent::ToolResult tr{ss.str(), false, meta};
    if (ctx.for_program) tr.program_value = meta;
    return tr;
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

// 8) ssh_disconnect（变更类：主动断开指定主机复用连接并清理其端口转发）
class SshDisconnectTool final : public agent::ITool {
public:
  SshDisconnectTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_disconnect",
        "Close the active multiplexed SSH connection and all port forwards for an authorized host.",
        {{"type", "object"},
         {"properties", {
             {"host", {{"type", "string"}, {"description", "Authorized SSH host id to disconnect."}}},
         }},
         {"required", nlohmann::json::array({"host"})}},
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string h = args.value("host", "");
    return {"generic", "SSH 断开 [" + h + "]", "close multiplexed session", {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext&) override {
    const std::string host_id = args.value("host", "");
    auto prof = requireAuthorizedHost(*store_, host_id);
    if (!prof) return {prof.error().message, true};
    const auto rep = pool_->disconnect(host_id);
    if (!rep.was_connected) {
      return {"SSH host '" + host_id + "' was not connected.", false,
              nlohmann::json{{"host", host_id}, {"wasConnected", false}, {"closedForwards", 0}}};
    }
    return {"Disconnected SSH host '" + host_id + "' (closed " +
                std::to_string(rep.closed_forwards) + " port forward(s)).",
            false,
            nlohmann::json{{"host", host_id},
                           {"wasConnected", true},
                           {"closedForwards", rep.closed_forwards}}};
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

// 9) ssh_forward（变更类：开启或关闭本地到远端的 TCP 端口转发隧道）
class SshForwardTool final : public agent::ITool {
public:
  SshForwardTool(std::shared_ptr<compat::SshHostStore> store, std::shared_ptr<SshSessionPool> pool)
      : store_(std::move(store)), pool_(std::move(pool)) {}

  llm::ToolSchema schema() const override {
    return {
        "ssh_forward",
        "Open or close a local-to-remote SSH TCP port forward (`action: \"open\" | \"close\"`).",
        {{"type", "object"},
         {"properties", {
             {"action", {{"type", "string"}, {"enum", nlohmann::json::array({"open", "close"})}}},
             {"host", {{"type", "string"}, {"description", "Authorized SSH host id (required for action='open')."}}},
             {"remote_port", {{"type", "integer"}, {"description", "Target remote TCP port 1..65535 (required for action='open')."}}},
             {"remote_host", {{"type", "string"}, {"description", "Target remote host reachable from SSH server (default '127.0.0.1')."}}},
             {"local_host", {{"type", "string"}, {"description", "Local bind IPv4 address (default '127.0.0.1')."}}},
             {"local_port", {{"type", "integer"}, {"description", "Local listen port 0..65535 (0 = auto-assign free port)."}}},
             {"forward_id", {{"type", "string"}, {"description", "Forward id returned by action='open' (required for action='close')."}}},
         }},
         {"required", nlohmann::json::array({"action"})}},
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return store_ && store_->hasAgentEnabledHost();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string action = args.value("action", "open");
    if (action == "close") {
      return {"generic", "关闭 SSH 转发", args.value("forward_id", ""), {}};
    }
    const std::string h = args.value("host", "");
    const int rp = args.value("remote_port", 0);
    const int lp = args.value("local_port", 0);
    return {"generic", "SSH 端口转发 [" + h + "]",
            ":" + std::to_string(lp) + " -> " + args.value("remote_host", "127.0.0.1") + ":" + std::to_string(rp),
            {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string action = args.value("action", "");
    if (action == "close") {
      const std::string fwd_id = args.value("forward_id", "");
      if (fwd_id.empty()) return {"`forward_id` is required for action='close'.", true};
      // 关闭转发前先反查其所属主机并校验 agent_tool_enabled 授权，阻断越权关闭非授权主机隧道
      std::string fwd_host_id;
      for (const auto& f : pool_->listForwards()) {
        if (f.id == fwd_id) {
          fwd_host_id = f.host_id;
          break;
        }
      }
      if (fwd_host_id.empty()) return {"Port forward '" + fwd_id + "' was not found.", true};
      auto prof = requireAuthorizedHost(*store_, fwd_host_id);
      if (!prof) return {prof.error().message, true};

      auto closed = pool_->closeForward(fwd_id);
      if (!closed) return {closed.error().message, true};
      if (!closed.value()) return {"Port forward '" + fwd_id + "' was not found.", true};
      return {"Closed SSH port forward `" + fwd_id + "`.", false,
              nlohmann::json{{"forwardId", fwd_id}, {"host", fwd_host_id}, {"closed", true}}};
    }

    if (action != "open") {
      return {"`action` must be 'open' or 'close'.", true};
    }

    const std::string host_id = args.value("host", "");
    auto prof = requireAuthorizedHost(*store_, host_id);
    if (!prof) return {prof.error().message, true};

    const int remote_port = args.value("remote_port", 0);
    const int local_port = args.value("local_port", 0);
    if (remote_port <= 0 || remote_port > 65535) {
      return {"`remote_port` must be an integer in 1..65535.", true};
    }
    if (local_port < 0 || local_port > 65535) {
      return {"`local_port` must be an integer in 0..65535.", true};
    }

    const std::string local_host = args.value("local_host", "127.0.0.1");
    const std::string remote_host = args.value("remote_host", "127.0.0.1");
    auto opened = pool_->openForward(host_id, local_host, static_cast<uint16_t>(local_port),
                                     remote_host, static_cast<uint16_t>(remote_port),
                                     ctx.interaction, ctx.stop);
    if (!opened) return {opened.error().message, true};

    const auto& f = opened.value();
    const std::string summary = "Listening on " + f.local_host + ":" + std::to_string(f.local_port) +
                                " -> " + f.host_id + " (" + f.remote_host + ":" +
                                std::to_string(f.remote_port) + "), forward_id=`" + f.id + "`";
    nlohmann::json meta = {
        {"forwardId", f.id},
        {"host", f.host_id},
        {"localHost", f.local_host},
        {"localPort", f.local_port},
        {"remoteHost", f.remote_host},
        {"remotePort", f.remote_port},
    };
    agent::ToolResult tr{summary, false, meta};
    if (ctx.for_program) tr.program_value = meta;
    return tr;
  }

private:
  std::shared_ptr<compat::SshHostStore> store_;
  std::shared_ptr<SshSessionPool> pool_;
};

}  // namespace

std::vector<std::shared_ptr<agent::ITool>> makeSshCrossHostTools(
    std::shared_ptr<compat::SshHostStore> host_store,
    std::shared_ptr<SshSessionPool> session_pool) {
  std::vector<std::shared_ptr<agent::ITool>> out;
  out.push_back(std::make_shared<SshListHostsTool>(host_store));
  out.push_back(std::make_shared<SshExecTool>(host_store, session_pool));
  out.push_back(std::make_shared<SshReadFileTool>(host_store, session_pool));
  out.push_back(std::make_shared<SshWriteFileTool>(host_store, session_pool));
  out.push_back(std::make_shared<SshListSearchTool>(host_store, session_pool));
  out.push_back(std::make_shared<SshTransferTool>(host_store, session_pool));
  out.push_back(std::make_shared<SshStatusTool>(host_store, session_pool));
  out.push_back(std::make_shared<SshDisconnectTool>(host_store, session_pool));
  out.push_back(std::make_shared<SshForwardTool>(host_store, session_pool));
  return out;
}

}  // namespace dsh::exec::ssh
