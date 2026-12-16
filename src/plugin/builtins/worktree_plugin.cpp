#include "plugin/builtins/builtin_registrars.h"
#include "plugin/services/worktree_service.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/storage_json.h"
#include "exec/world/local_world.h"
#include "llm/types.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_set>

namespace dsh::plugin {

namespace {

#if defined(_WIN32)
constexpr const char* kGitSafePrefix = "git -c core.hooksPath=NUL -c core.fsmonitor=false ";
#else
constexpr const char* kGitSafePrefix = "git -c core.hooksPath=/dev/null -c core.fsmonitor=false ";
#endif

// 本机 Shell 单引号字面量转义（Windows PowerShell 双写 ''，POSIX 单引号转义 '\''）
std::string shellSingleQuoteLocal(std::string_view s) {
  std::string out = "'";
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\'') {
#if defined(_WIN32)
      out += "''";
#else
      out += "'\\''";
#endif
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

std::string trimLine(std::string s) {
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
    s.pop_back();
  }
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
  return b > 0 ? s.substr(b) : s;
}

// 规范化并判断 candidate 是否位于 root 目录本身或其子路径内（Windows 忽略大小写，统一斜杠与目录边界）
bool isWithinPath(std::string_view root, std::string_view candidate) {
  auto norm = [](std::string_view p) {
    std::string out(p);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() > 1 && out.back() == '/') {
      if (out.size() == 3 && out[1] == ':') break;
      out.pop_back();
    }
#if defined(_WIN32)
    for (char& c : out) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
#endif
    return out;
  };
  const std::string r = norm(root);
  const std::string c = norm(candidate);
  if (r.empty() || c.empty()) return false;
  if (c == r) return true;
  if (c.size() <= r.size() || !c.starts_with(r)) return false;
  return r.back() == '/' || c[r.size()] == '/';
}

// 校验并规范化分支名：允许保留 '/' 层级（如 feat/login-retry），严格拦截路径穿越与危险元字符
Result<std::string> validateWorktreeBranch(std::string_view raw) {
  std::string br = trimLine(std::string(raw));
  if (br.empty()) {
    return "dsh-" + crypto::randomUuidV4().substr(0, 8);
  }
  if (br.front() == '-' || br.front() == '/' || br.back() == '/' || br.back() == '.' ||
      br.find("..") != std::string::npos || br.find("@{") != std::string::npos) {
    return Error::make(ErrorDomain::Tool, "WORKTREE_INVALID_ARGUMENT",
                       "Invalid worktree branch name: " + br);
  }
  for (unsigned char c : br) {
    if (c <= 0x20 || c == 0x7F || c == '\\' || c == ':' || c == '*' || c == '?' || c == '[' ||
        c == '~' || c == '^' || c == '"' || c == '\'' || c == '`' || c == '$' || c == ';' ||
        c == '&' || c == '|' || c == '<' || c == '>') {
      return Error::make(ErrorDomain::Tool, "WORKTREE_INVALID_ARGUMENT",
                         "Disallowed character in worktree branch name: " + br);
    }
  }

  size_t start = 0;
  while (start <= br.size()) {
    const size_t slash = br.find('/', start);
    const std::string_view seg = (slash == std::string::npos)
                                     ? std::string_view(br).substr(start)
                                     : std::string_view(br).substr(start, slash - start);
    if (seg.empty() || seg == "." || seg == ".." || seg.front() == '.' || seg.ends_with(".lock")) {
      return Error::make(ErrorDomain::Tool, "WORKTREE_INVALID_ARGUMENT",
                         "Invalid path segment in worktree branch name: " + br);
    }
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return br;
}

// 校验并清洗 Git 基准引用（保留 origin/main、v1.0.0、HEAD~1 等合法分隔符，阻断前导 - 与命令注入字符）
Result<std::string> validateGitRef(std::string_view raw) {
  const std::string trimmed = trimLine(std::string(raw));
  if (trimmed.empty()) return std::string{"HEAD"};
  if (trimmed.front() == '-' || trimmed.find("..") != std::string::npos) {
    return Error::make(ErrorDomain::Tool, "INVALID_GIT_REF",
                       "Invalid base Git ref: " + trimmed);
  }
  for (unsigned char c : trimmed) {
    const bool ok = std::isalnum(c) || c == '/' || c == '.' || c == '-' || c == '_' || c == '~' || c == '^';
    if (!ok) {
      return Error::make(ErrorDomain::Tool, "INVALID_GIT_REF",
                         "Disallowed character in base Git ref: " + trimmed);
    }
  }
  return trimmed;
}

// 确保 .agents/worktrees 已写入公共 Git 目录的 info/exclude，避免未跟踪工作树污染 git status
void ensureWorktreesExcluded(exec::LocalWorld& probe_world,
                             const std::filesystem::path& repo_path,
                             const std::string& repo_root_utf8,
                             std::stop_token stop = {}) {
  std::filesystem::path git_common = repo_path / ".git";
  if (auto gd = probe_world.runCommand({std::string(kGitSafePrefix) + "rev-parse --git-common-dir", repo_root_utf8, 8000}, stop);
      gd && gd->exit_code == 0) {
    const std::string raw_gd = trimLine(gd->stdout_text);
    if (!raw_gd.empty()) {
      std::filesystem::path cand(utf::utf8ToWide(raw_gd));
      git_common = cand.is_absolute() ? cand : (repo_path / cand);
    }
  }

  std::error_code ec;
  const std::filesystem::path info_dir = git_common.lexically_normal() / "info";
  std::filesystem::create_directories(info_dir, ec);
  const std::filesystem::path exclude_file = info_dir / "exclude";

  std::string existing;
  {
    std::ifstream fin(exclude_file, std::ios::binary);
    if (fin.is_open()) {
      existing.assign(std::istreambuf_iterator<char>(fin), std::istreambuf_iterator<char>());
    }
  }
  if (existing.find(".agents/worktrees") != std::string::npos) return;

  std::ofstream fout(exclude_file, std::ios::binary | std::ios::app);
  if (fout.is_open()) {
    if (!existing.empty() && existing.back() != '\n') fout.put('\n');
    fout.write(".agents/worktrees/\n", 19);
  }
}

nlohmann::json makeCreatedPayload(const std::string& wt_path,
                                  const std::string& branch,
                                  const std::string& base_commit,
                                  const std::string& repo_root) {
  return {{"path", wt_path},
          {"branch", branch.empty() ? std::string{"HEAD"} : branch},
          {"baseCommit", base_commit},
          {"repositoryRoot", repo_root}};
}

bool isPathStrictlyInsidePool(const std::filesystem::path& wt_path, const std::filesystem::path& repo_path) {
  std::error_code ec;
  const auto pool_norm = std::filesystem::weakly_canonical(repo_path / ".agents" / "worktrees", ec);
  const auto wt_norm = std::filesystem::weakly_canonical(wt_path, ec);
  if (pool_norm.empty() || wt_norm.empty() || wt_norm == pool_norm) return false;
  auto pit = pool_norm.begin();
  auto wit = wt_norm.begin();
  for (; pit != pool_norm.end() && wit != wt_norm.end(); ++pit, ++wit) {
    if (*pit != *wit) return false;
  }
  return pit == pool_norm.end() && wit != wt_norm.end();
}

class WorktreeServiceImpl final : public WorktreeService,
                                  public std::enable_shared_from_this<WorktreeServiceImpl> {
public:
  WorktreeServiceImpl(std::filesystem::path dsh_home,
                      std::shared_ptr<exec::WorldRegistry> worlds,
                      std::shared_ptr<agent::SessionManager> smgr,
                      std::shared_ptr<compat::SessionStore> sstore,
                      ThreadPool* pool)
      : dsh_home_(std::move(dsh_home)),
        worlds_(std::move(worlds)),
        smgr_(std::move(smgr)),
        sstore_(std::move(sstore)),
        pool_(pool),
        snap_(std::make_shared<WorktreeSnapshot>()) {}

  std::shared_ptr<const WorktreeSnapshot> snapshot() const override {
    std::scoped_lock lk(mu_);
    return snap_;
  }

  void setRetainOnArchive(bool retain) override {
    retain_on_archive_.store(retain, std::memory_order_relaxed);
  }

  void setUiNotify(std::function<void()> cb) override {
    std::scoped_lock lk(mu_);
    ui_notify_ = std::move(cb);
  }

  void shutdownAndDrain() {
    {
      std::scoped_lock lk(task_mu_);
      stopping_ = true;
      stop_src_.request_stop();
    }
    std::unique_lock lk(task_mu_);
    task_cv_.wait(lk, [&]() { return active_tasks_ == 0; });
    setUiNotify(nullptr);
  }

  Result<WorktreeBindingInfo> enterWorktreeImpl(std::string_view session_id,
                                                std::string_view source_workspace,
                                                std::string_view name,
                                                std::string_view from_ref,
                                                bool suppress_loop_event,
                                                std::stop_token stop = {}) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "ABORTED", "enter_worktree cancelled");
    }
    auto branch_res = validateWorktreeBranch(name);
    if (!branch_res) return branch_res.error();
    const std::string req_branch = branch_res.value();

    const std::filesystem::path src_dir =
        source_workspace.empty() ? std::filesystem::current_path()
                                 : std::filesystem::path(utf::utf8ToWide(source_workspace));

    exec::LocalWorld probe_world(src_dir, agent::SandboxMode::DangerFullAccess);

    // 优先通过 worktree list --porcelain 获取主仓库根目录，避免在已有工作树内嵌套创建 .agents/worktrees
    std::string repo_root;
    if (auto wt_list = probe_world.runCommand({std::string(kGitSafePrefix) + "worktree list --porcelain", {}, 10000}, stop);
        wt_list && wt_list->exit_code == 0) {
      const std::string& out = wt_list->stdout_text;
      if (out.starts_with("worktree ")) {
        const size_t nl = out.find('\n');
        repo_root = trimLine(out.substr(9, nl == std::string::npos ? std::string::npos : nl - 9));
      }
    }
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "ABORTED", "enter_worktree cancelled");
    }
    if (repo_root.empty()) {
      auto top_res = probe_world.runCommand({std::string(kGitSafePrefix) + "rev-parse --show-toplevel", {}, 10000}, stop);
      if (!top_res || top_res->exit_code != 0) {
        return Error::make(ErrorDomain::Tool, "NOT_A_GIT_REPO",
                           "Workspace is not inside a Git repository: " + std::string(source_workspace));
      }
      repo_root = trimLine(top_res->stdout_text);
    }

    const std::filesystem::path repo_path = std::filesystem::path(utf::utf8ToWide(repo_root)).lexically_normal();
    repo_root = utf::wideToUtf8(repo_path.wstring());

    // 使用 git check-ref-format 复核分支合法性
    auto fmt_res = probe_world.runCommand(
        {std::string(kGitSafePrefix) + "check-ref-format " + shellSingleQuoteLocal("refs/heads/" + req_branch),
         repo_root, 8000},
        stop);
    if (!fmt_res || fmt_res->exit_code != 0) {
      return Error::make(ErrorDomain::Tool, "WORKTREE_INVALID_ARGUMENT",
                         "Invalid Git branch format: " + req_branch);
    }

    ensureWorktreesExcluded(probe_world, repo_path, repo_root, stop);

    std::filesystem::path rel_branch_path;
    {
      size_t s = 0;
      while (s <= req_branch.size()) {
        const size_t sl = req_branch.find('/', s);
        const std::string_view part = (sl == std::string::npos)
                                          ? std::string_view(req_branch).substr(s)
                                          : std::string_view(req_branch).substr(s, sl - s);
        rel_branch_path /= utf::utf8ToWide(part);
        if (sl == std::string::npos) break;
        s = sl + 1;
      }
    }

    const std::filesystem::path pool_dir = repo_path / ".agents" / "worktrees";
    const std::filesystem::path wt_dir = (pool_dir / rel_branch_path).lexically_normal();
    std::error_code ec;
    const bool already_exists = std::filesystem::exists(wt_dir / ".git", ec);

    std::string base_commit;
    if (!already_exists) {
      auto ref_res = validateGitRef(from_ref);
      if (!ref_res) return ref_res.error();
      const std::string& target_ref = ref_res.value();

      auto rev_res = probe_world.runCommand(
          {std::string(kGitSafePrefix) + "rev-parse --verify --end-of-options " +
               shellSingleQuoteLocal(target_ref + "^{commit}"),
           repo_root, 10000},
          stop);
      if (!rev_res || rev_res->exit_code != 0) {
        return Error::make(ErrorDomain::Tool, "INVALID_GIT_REF",
                           "Unable to resolve commit for ref: " + target_ref);
      }
      base_commit = trimLine(rev_res->stdout_text);

      std::filesystem::create_directories(wt_dir.parent_path(), ec);
      const std::string wt_utf8 = utf::wideToUtf8(wt_dir.wstring());

      auto add_res = probe_world.runCommand(
          {std::string(kGitSafePrefix) + "worktree add -b " + shellSingleQuoteLocal(req_branch) + " -- " +
               shellSingleQuoteLocal(wt_utf8) + " " + shellSingleQuoteLocal(base_commit),
           repo_root, 30000},
          stop);
      if (!add_res || add_res->exit_code != 0) {
        if (stop.stop_requested()) {
          return Error::make(ErrorDomain::Cancelled, "ABORTED", "enter_worktree cancelled");
        }
        add_res = probe_world.runCommand(
            {std::string(kGitSafePrefix) + "worktree add -- " + shellSingleQuoteLocal(wt_utf8) + " " +
                 shellSingleQuoteLocal(req_branch),
             repo_root, 30000},
            stop);
        if (!add_res || add_res->exit_code != 0) {
          const std::string err = add_res ? trimLine(add_res->stderr_text + " " + add_res->stdout_text)
                                          : add_res.error().message;
          return Error::make(ErrorDomain::Tool, "WORKTREE_CREATE_FAILED", "git worktree add failed: " + err);
        }
      }
    }

    const std::string wt_utf8 = utf::wideToUtf8(wt_dir.wstring());
    exec::LocalWorld wt_world_probe(wt_dir, agent::SandboxMode::DangerFullAccess);
    std::string branch = req_branch;
    if (auto br = wt_world_probe.runCommand({std::string(kGitSafePrefix) + "rev-parse --abbrev-ref HEAD", wt_utf8, 8000}, stop);
        br && br->exit_code == 0) {
      const std::string detected = trimLine(br->stdout_text);
      if (!detected.empty() && detected != "HEAD") branch = detected;
    }
    if (base_commit.empty()) {
      if (auto hc = wt_world_probe.runCommand({std::string(kGitSafePrefix) + "rev-parse HEAD", wt_utf8, 8000}, stop);
          hc && hc->exit_code == 0) {
        base_commit = trimLine(hc->stdout_text);
      }
    }

    if (worlds_ && !session_id.empty()) {
      auto isolated_world = std::make_shared<exec::LocalWorld>(wt_dir, worlds_->defaultSandboxMode());
      worlds_->bindSessionWorld(std::string(session_id), std::move(isolated_world));
    }
    if (!session_id.empty()) {
      if (auto sm = smgr_.lock()) {
        if (auto loop = sm->findLiveSession(session_id)) {
          loop->setWorkspaceRoot(wt_utf8);
          if (!suppress_loop_event) {
            if (!already_exists) {
              (void)loop->appendPluginEvent("worktree", "created",
                                            makeCreatedPayload(wt_utf8, branch, base_commit, repo_root));
            } else {
              nlohmann::json entered_payload = {{"path", wt_utf8}, {"repositoryRoot", repo_root}};
              if (!branch.empty()) entered_payload["branch"] = branch;
              (void)loop->appendPluginEvent("worktree", "entered", std::move(entered_payload));
            }
          }
        }
      }
    }

    WorktreeBindingInfo info{
        std::string(session_id), req_branch, branch, base_commit, wt_utf8, repo_root, {}, !already_exists};

    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      auto next = std::make_shared<WorktreeSnapshot>(*snap_);
      if (!session_id.empty()) {
        next->by_session[std::string(session_id)] = info;
        if (!already_exists) {
          auto& owned = created_by_session_[std::string(session_id)];
          const bool seen = std::any_of(owned.begin(), owned.end(),
                                        [&](const WorktreeBindingInfo& x) { return x.worktree_path == info.worktree_path; });
          if (!seen) owned.push_back(info);
        }
      }
      next->recent_worktrees.erase(
          std::remove_if(next->recent_worktrees.begin(), next->recent_worktrees.end(),
                         [&](const WorktreeBindingInfo& x) { return x.worktree_path == info.worktree_path; }),
          next->recent_worktrees.end());
      next->recent_worktrees.insert(next->recent_worktrees.begin(), info);
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
    return info;
  }

  Result<WorktreeBindingInfo> enterWorktree(std::string_view session_id,
                                            std::string_view source_workspace,
                                            std::string_view name,
                                            std::string_view from_ref) override {
    return enterWorktreeImpl(session_id, source_workspace, name, from_ref, false);
  }

  Result<WorktreeBindingInfo> exitWorktreeImpl(std::string_view session_id, bool* live_loop_updated = nullptr) {
    WorktreeBindingInfo old_info;
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      auto it = snap_->by_session.find(std::string(session_id));
      if (it == snap_->by_session.end()) {
        return Error::make(ErrorDomain::Tool, "NOT_IN_WORKTREE",
                           "Current session is not bound to an active Git worktree");
      }
      old_info = it->second;
      auto next = std::make_shared<WorktreeSnapshot>(*snap_);
      next->by_session.erase(std::string(session_id));
      snap_ = std::move(next);
      notify = ui_notify_;
    }

    if (worlds_) {
      worlds_->unbindSessionWorld(session_id);
    }
    bool updated_live = false;
    if (auto sm = smgr_.lock()) {
      if (auto loop = sm->findLiveSession(session_id)) {
        // 退出 worktree 时确保落盘标准 workspace-root/change（若工作区根已相等则显式补记，避免重载复活）
        const bool same_root = (loop->options().workspace_root == old_info.repo_root);
        loop->setWorkspaceRoot(old_info.repo_root);
        if (same_root && !old_info.repo_root.empty()) {
          nlohmann::json ev_data = {{"cwd", old_info.repo_root}};
          if (worlds_) {
            if (auto w = worlds_->resolve(session_id, old_info.repo_root); w && w->isRemote()) {
              ev_data["host"] = {{"id", w->worldId()}, {"cwd", w->workspaceRoot()}};
            }
          }
          (void)loop->appendDomainEvent("workspace-root/change", std::move(ev_data));
        }
        updated_live = true;
      }
    }
    if (live_loop_updated) *live_loop_updated = updated_live;
    if (notify) notify();
    return old_info;
  }

  Result<WorktreeBindingInfo> exitWorktree(std::string_view session_id) override {
    return exitWorktreeImpl(session_id);
  }

  void enterWorktreeAsync(std::string_view session_id,
                          std::string_view source_workspace,
                          std::string_view name,
                          std::string_view from_ref,
                          std::function<void(Result<WorktreeBindingInfo>)> on_done) override {
    auto self = shared_from_this();
    auto bg = acquireBusyGuard();
    postTrackedTask([self, bg = std::move(bg),
                     sid = std::string(session_id),
                     ws = std::string(source_workspace),
                     nm = std::string(name),
                     ref = std::string(from_ref),
                     cb = std::move(on_done)]() mutable {
      auto res = self->enterWorktree(sid, ws, nm, ref);
      bg.reset();
      if (cb) cb(std::move(res));
    });
  }

  void exitWorktreeAsync(std::string_view session_id,
                         std::function<void(Result<WorktreeBindingInfo>)> on_done) override {
    auto self = shared_from_this();
    auto bg = acquireBusyGuard();
    postTrackedTask([self, bg = std::move(bg), sid = std::string(session_id), cb = std::move(on_done)]() mutable {
      auto res = self->exitWorktree(sid);
      bg.reset();
      if (cb) cb(std::move(res));
    });
  }

  // 枚举本地分支与 origin/* 远程分支，当前分支固定排在首位
  Result<std::vector<WorktreeBranchOption>> listCandidateBranches(
      std::string_view workspace_utf8) const override {
    const std::filesystem::path src_dir =
        workspace_utf8.empty() ? std::filesystem::current_path()
                               : std::filesystem::path(utf::utf8ToWide(workspace_utf8));
    std::error_code ec;
    if (!std::filesystem::exists(src_dir, ec)) {
      return Error::make(ErrorDomain::Tool, "NOT_A_GIT_REPO",
                         "Workspace directory does not exist: " + std::string(workspace_utf8));
    }
    exec::LocalWorld probe(src_dir, agent::SandboxMode::DangerFullAccess);
    const auto stop = stop_src_.get_token();
    auto refs = probe.runCommand(
        {std::string(kGitSafePrefix) + "for-each-ref --format=%(refname) refs/heads refs/remotes/origin", {}, 8000},
        stop);
    if (!refs || refs->exit_code != 0) {
      return Error::make(ErrorDomain::Tool, "NOT_A_GIT_REPO",
                         "Workspace is not inside a Git repository: " + std::string(workspace_utf8));
    }
    std::string cur_branch;
    if (auto hr = probe.runCommand({std::string(kGitSafePrefix) + "rev-parse --abbrev-ref HEAD", {}, 5000}, stop);
        hr && hr->exit_code == 0) {
      const std::string det = trimLine(hr->stdout_text);
      if (!det.empty() && det != "HEAD") cur_branch = det;
    }

    std::vector<WorktreeBranchOption> locals;
    std::vector<WorktreeBranchOption> remotes;
    const std::string& out = refs->stdout_text;
    for (size_t pos = 0; pos < out.size();) {
      const size_t nl = out.find('\n', pos);
      const std::string ref = trimLine(nl == std::string::npos ? out.substr(pos) : out.substr(pos, nl - pos));
      if (ref.starts_with("refs/heads/")) {
        const std::string name = ref.substr(11);
        if (!name.empty()) locals.push_back({name, name == cur_branch, false});
      } else if (ref.starts_with("refs/remotes/origin/")) {
        const std::string tail = ref.substr(20);
        if (!tail.empty() && tail != "HEAD") remotes.push_back({"origin/" + tail, false, true});
      }
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
    auto byRank = [](const WorktreeBranchOption& a, const WorktreeBranchOption& b) {
      if (a.is_current != b.is_current) return a.is_current;
      return a.name < b.name;
    };
    std::sort(locals.begin(), locals.end(), byRank);
    std::sort(remotes.begin(), remotes.end(), byRank);
    locals.insert(locals.end(), std::make_move_iterator(remotes.begin()), std::make_move_iterator(remotes.end()));
    return locals;
  }

  Result<WorktreeBindingInfo> createWorktreeWithOptions(std::string_view session_id,
                                                        std::string_view workspace_utf8,
                                                        std::string_view base_branch,
                                                        std::string_view custom_branch_name) override {
    auto ref_res = validateGitRef(base_branch);
    if (!ref_res) return ref_res.error();
    auto br_res = validateWorktreeBranch(custom_branch_name);
    if (!br_res) return br_res.error();
    return enterWorktreeImpl(session_id, workspace_utf8, br_res.value(), ref_res.value(), false);
  }

  void listCandidateBranchesAsync(
      std::string_view workspace_utf8,
      std::function<void(Result<std::vector<WorktreeBranchOption>>)> on_done) override {
    auto self = shared_from_this();
    postTrackedTask([self, ws = std::string(workspace_utf8), cb = std::move(on_done)]() {
      auto res = self->listCandidateBranches(ws);
      if (cb) cb(std::move(res));
    });
  }

  void createWorktreeWithOptionsAsync(
      std::string_view session_id,
      std::string_view workspace_utf8,
      std::string_view base_branch,
      std::string_view custom_branch_name,
      std::function<void(Result<WorktreeBindingInfo>)> on_done) override {
    auto self = shared_from_this();
    auto bg = acquireBusyGuard();
    postTrackedTask([self, bg = std::move(bg), sid = std::string(session_id), ws = std::string(workspace_utf8),
                     base = std::string(base_branch), br = std::string(custom_branch_name),
                     cb = std::move(on_done)]() mutable {
      auto res = self->createWorktreeWithOptions(sid, ws, base, br);
      bg.reset();
      if (cb) cb(std::move(res));
    });
  }

  void restoreSessionRecords(
      std::string_view session_id,
      const std::vector<std::pair<std::string, nlohmann::json>>& records) override {
    if (session_id.empty()) return;
    std::optional<WorktreeBindingInfo> active_wt;
    std::vector<WorktreeBindingInfo> created_list;

    for (const auto& [etype, data] : records) {
      if (!data.is_object()) continue;
      const bool is_created = (etype == "plugin:worktree/created" || etype == "plugin:worktree:created");
      const bool is_entered = (etype == "plugin:worktree/entered" || etype == "plugin:worktree:entered");
      const bool is_exited = (etype == "plugin:worktree/exited" || etype == "plugin:worktree:exited");

      if (is_created || is_entered) {
        WorktreeBindingInfo info;
        info.session_id = std::string(session_id);
        info.worktree_path = llm::jsonStrOr(data, "path");
        info.branch = llm::jsonStrOr(data, "branch", llm::jsonStrOr(data, "name"));
        info.name = llm::jsonStrOr(data, "name", info.branch);
        info.base_commit = llm::jsonStrOr(data, "baseCommit");
        info.repo_root = llm::jsonStrOr(data, "repositoryRoot");
        info.created = is_created || llm::jsonBoolOr(data, "created", false);
        if (!info.worktree_path.empty()) {
          if (info.created) {
            const bool seen = std::any_of(created_list.begin(), created_list.end(),
                                          [&](const WorktreeBindingInfo& x) {
                                            return x.worktree_path == info.worktree_path;
                                          });
            if (!seen) created_list.push_back(info);
          }
          active_wt = std::move(info);
        }
      } else if (is_exited) {
        active_wt.reset();
      } else if (etype == "workspace-root/change") {
        // 工作目录切出当前 worktree 路径（含子目录包含判定）即视为退出 worktree
        const std::string next_cwd = llm::jsonStrOr(data, "cwd");
        if (active_wt.has_value() && !next_cwd.empty() && !isWithinPath(active_wt->worktree_path, next_cwd)) {
          active_wt.reset();
        }
      }
    }

    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      const std::string sid(session_id);
      if (!created_list.empty()) {
        created_by_session_[sid] = std::move(created_list);
      }
      auto next = std::make_shared<WorktreeSnapshot>(*snap_);
      if (active_wt.has_value()) {
        std::error_code ec;
        const std::filesystem::path p(utf::utf8ToWide(active_wt->worktree_path));
        if (std::filesystem::exists(p, ec)) {
          next->by_session[sid] = *active_wt;
          next->recent_worktrees.erase(
              std::remove_if(next->recent_worktrees.begin(), next->recent_worktrees.end(),
                             [&](const WorktreeBindingInfo& x) { return x.worktree_path == active_wt->worktree_path; }),
              next->recent_worktrees.end());
          next->recent_worktrees.insert(next->recent_worktrees.begin(), *active_wt);
          if (worlds_) {
            worlds_->bindSessionWorld(sid, std::make_shared<exec::LocalWorld>(p, worlds_->defaultSandboxMode()));
          }
        } else {
          next->by_session.erase(sid);
          if (worlds_) worlds_->unbindSessionWorld(sid);
        }
      } else {
        next->by_session.erase(sid);
        if (worlds_) worlds_->unbindSessionWorld(sid);
      }
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
  }

  void onSessionDisposed(std::string_view session_id) {
    {
      std::scoped_lock lk(mu_);
      if (snap_->by_session.contains(std::string(session_id))) {
        auto next = std::make_shared<WorktreeSnapshot>(*snap_);
        next->by_session.erase(std::string(session_id));
        snap_ = std::move(next);
      }
      if (worlds_) worlds_->unbindSessionWorld(session_id);
    }
    scheduleArchiveReclamationCheck(std::string(session_id));
  }

  // Hero 预创建的隔离工作树在新会话启动且目录匹配时自动移交绑定至真实会话 ID
  void onSessionCreated(std::string_view session_id, bool is_subagent) {
    pollWorkspaceArchiveChanges();
    if (is_subagent || session_id.empty()) return;
    std::optional<WorktreeBindingInfo> hero_info;
    {
      std::scoped_lock lk(mu_);
      if (auto it = snap_->by_session.find("__hero_new_session__"); it != snap_->by_session.end()) {
        hero_info = it->second;
      }
    }
    if (!hero_info) return;
    auto sm = smgr_.lock();
    auto live = sm ? sm->findLiveSession(session_id) : nullptr;
    if (!live || !isWithinPath(hero_info->worktree_path, live->options().workspace_root)) return;

    WorktreeBindingInfo bound = *hero_info;
    bound.session_id.assign(session_id);
    if (worlds_) {
      worlds_->unbindSessionWorld("__hero_new_session__");
      const std::filesystem::path wt_p(utf::utf8ToWide(bound.worktree_path));
      worlds_->bindSessionWorld(bound.session_id, std::make_shared<exec::LocalWorld>(wt_p, worlds_->defaultSandboxMode()));
    }
    (void)live->appendPluginEvent("worktree", "created",
                                  makeCreatedPayload(bound.worktree_path, bound.branch, bound.base_commit, bound.repo_root));
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      auto next = std::make_shared<WorktreeSnapshot>(*snap_);
      next->by_session.erase("__hero_new_session__");
      next->by_session[bound.session_id] = bound;
      created_by_session_[bound.session_id].push_back(bound);
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
  }

  void pollWorkspaceArchiveChanges() {
    scheduleArchiveReclamationCheck({});
  }

private:
  bool retainOnArchiveEnabled() const noexcept {
    return retain_on_archive_.load(std::memory_order_relaxed);
  }

  void postTrackedTask(std::function<void()> fn) {
    {
      std::scoped_lock lk(task_mu_);
      if (stopping_) return;
      ++active_tasks_;
    }
    auto self = shared_from_this();
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      {
        std::scoped_lock lk(self->task_mu_);
        if (self->active_tasks_ > 0) --self->active_tasks_;
      }
      self->task_cv_.notify_all();
    });
    if (pool_) {
      pool_->post([fn = std::move(fn), g = std::move(guard)]() { fn(); });
    } else {
      fn();
    }
  }

  // 后台异步检查已归档会话并回收其新建的干净未引用工作树（绝不在 UI 渲染路径访问磁盘）
  void scheduleArchiveReclamationCheck(std::string hinted_session_id) {
    if (retainOnArchiveEnabled() || dsh_home_.empty()) return;
    auto self = shared_from_this();
    const auto stop_tok = stop_src_.get_token();
    postTrackedTask([self, stop_tok, hinted = std::move(hinted_session_id)]() {
      if (stop_tok.stop_requested() || self->retainOnArchiveEnabled()) return;
      std::error_code ec;
      const auto ws_file = self->dsh_home_ / "storages" / "workspace.json";
      if (!std::filesystem::exists(ws_file, ec)) return;
      const auto mtime = std::filesystem::last_write_time(ws_file, ec).time_since_epoch().count();
      if (!ec && hinted.empty()) {
        std::scoped_lock lk(self->mu_);
        if (mtime == self->last_workspace_mtime_) return;
        self->last_workspace_mtime_ = mtime;
      } else if (!ec) {
        std::scoped_lock lk(self->mu_);
        self->last_workspace_mtime_ = mtime;
      }

      compat::WorkspaceStore ws_store(self->dsh_home_ / "storages");
      auto ws_snap = ws_store.load();
      if (!ws_snap) return;

      std::unordered_set<std::string> archived_now(ws_snap->archived_session_ids.begin(),
                                                   ws_snap->archived_session_ids.end());
      std::vector<std::string> newly_archived;
      {
        std::scoped_lock lk(self->mu_);
        // 取消归档的会话允许日后再次归档时触发检查
        for (auto it = self->reclaimed_sessions_.begin(); it != self->reclaimed_sessions_.end();) {
          if (!archived_now.contains(*it)) it = self->reclaimed_sessions_.erase(it);
          else ++it;
        }
        if (!hinted.empty() && archived_now.contains(hinted) && !self->reclaimed_sessions_.contains(hinted)) {
          self->reclaimed_sessions_.insert(hinted);
          newly_archived.push_back(hinted);
        }
        for (const auto& sid : ws_snap->archived_session_ids) {
          if (!self->reclaimed_sessions_.contains(sid)) {
            self->reclaimed_sessions_.insert(sid);
            newly_archived.push_back(sid);
          }
        }
      }

      for (const auto& sid : newly_archived) {
        if (stop_tok.stop_requested() || self->retainOnArchiveEnabled()) break;
        self->reclaimSessionWorktreesSync(sid, archived_now, stop_tok);
      }
    });
  }

  void reclaimSessionWorktreesSync(const std::string& session_id,
                                   const std::unordered_set<std::string>& archived_ids,
                                   std::stop_token stop) {
    std::vector<WorktreeBindingInfo> candidates;
    {
      std::scoped_lock lk(mu_);
      if (auto it = created_by_session_.find(session_id); it != created_by_session_.end()) {
        candidates = it->second;
      }
    }

    // 冷会话回退：从落盘会话日志流式扫描本会话自身创建的 plugin:worktree/created 记录
    if (candidates.empty() && sstore_) {
      if (auto loaded = sstore_->readSessionById(std::nullopt, session_id)) {
        const uint64_t inherited = loaded->inherited_event_count;
        for (const auto& ev : loaded->events) {
          if (ev.seq < inherited || !ev.data.is_object()) continue;
          const bool is_created = (ev.type == "plugin:worktree/created" || ev.type == "plugin:worktree:created" ||
                                   ((ev.type == "plugin:worktree/entered" || ev.type == "plugin:worktree:entered") &&
                                    llm::jsonBoolOr(ev.data, "created", false)));
          if (!is_created) continue;
          WorktreeBindingInfo info;
          info.session_id = session_id;
          info.worktree_path = llm::jsonStrOr(ev.data, "path");
          info.branch = llm::jsonStrOr(ev.data, "branch");
          info.repo_root = llm::jsonStrOr(ev.data, "repositoryRoot");
          if (!info.worktree_path.empty() && !info.repo_root.empty()) {
            candidates.push_back(std::move(info));
          }
        }
      }
    }

    if (candidates.empty()) return;

    bool any_removed = false;
    for (const auto& cand : candidates) {
      if (stop.stop_requested() || retainOnArchiveEnabled()) return;

      // 若仍有其他未归档会话绑定同一工作树，保留不删
      bool referenced_elsewhere = false;
      {
        std::scoped_lock lk(mu_);
        for (const auto& [other_sid, binfo] : snap_->by_session) {
          if (other_sid != session_id && !archived_ids.contains(other_sid) &&
              binfo.worktree_path == cand.worktree_path) {
            referenced_elsewhere = true;
            break;
          }
        }
      }
      if (referenced_elsewhere) continue;

      const std::filesystem::path wt_path(utf::utf8ToWide(cand.worktree_path));
      const std::filesystem::path repo_path(utf::utf8ToWide(cand.repo_root));
      std::error_code ec;
      if (!std::filesystem::exists(wt_path, ec) || !isPathStrictlyInsidePool(wt_path, repo_path)) {
        continue;
      }

      exec::LocalWorld wt_world(wt_path, agent::SandboxMode::DangerFullAccess);
      auto st_res = wt_world.runCommand(
          {std::string(kGitSafePrefix) + "status --porcelain --untracked-files=all", cand.worktree_path, 10000}, stop);
      if (!st_res || st_res->exit_code != 0 || !trimLine(st_res->stdout_text).empty()) {
        // 含未提交或未跟踪改动时安全保留，绝不强制删除
        continue;
      }

      exec::LocalWorld repo_world(repo_path, agent::SandboxMode::DangerFullAccess);
      auto rm_res = repo_world.runCommand(
          {std::string(kGitSafePrefix) + "worktree remove -- " + shellSingleQuoteLocal(cand.worktree_path),
           cand.repo_root, 20000},
          stop);
      if (rm_res && rm_res->exit_code == 0) {
        any_removed = true;
        std::scoped_lock lk(mu_);
        auto next = std::make_shared<WorktreeSnapshot>(*snap_);
        next->by_session.erase(session_id);
        next->recent_worktrees.erase(
            std::remove_if(next->recent_worktrees.begin(), next->recent_worktrees.end(),
                           [&](const WorktreeBindingInfo& x) { return x.worktree_path == cand.worktree_path; }),
            next->recent_worktrees.end());
        snap_ = std::move(next);
        if (worlds_) worlds_->unbindSessionWorld(session_id);
      }
    }

    if (any_removed) {
      std::function<void()> notify;
      {
        std::scoped_lock lk(mu_);
        notify = ui_notify_;
      }
      if (notify) notify();
    }
  }

  // 引用计数维护异步忙态，防止并发操作交错完成时提前清零 busy
  std::shared_ptr<void> acquireBusyGuard() {
    adjustBusy(+1);
    auto self = shared_from_this();
    return std::shared_ptr<void>(nullptr, [self](void*) noexcept { self->adjustBusy(-1); });
  }

  void adjustBusy(int delta) {
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      if (delta > 0) ++busy_ops_;
      else if (busy_ops_ > 0) --busy_ops_;
      const bool next_busy = (busy_ops_ > 0);
      if (snap_->busy == next_busy) return;
      auto next = std::make_shared<WorktreeSnapshot>(*snap_);
      next->busy = next_busy;
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
  }

  std::filesystem::path dsh_home_;
  std::shared_ptr<exec::WorldRegistry> worlds_;
  std::weak_ptr<agent::SessionManager> smgr_;
  std::shared_ptr<compat::SessionStore> sstore_;
  ThreadPool* pool_ = nullptr;
  std::atomic<bool> retain_on_archive_{false};

  mutable std::mutex task_mu_;
  std::condition_variable task_cv_;
  std::stop_source stop_src_;
  bool stopping_ = false;
  size_t active_tasks_ = 0;

  mutable std::mutex mu_;
  size_t busy_ops_ = 0;
  std::shared_ptr<const WorktreeSnapshot> snap_;
  std::unordered_map<std::string, std::vector<WorktreeBindingInfo>> created_by_session_;
  std::unordered_set<std::string> reclaimed_sessions_;
  int64_t last_workspace_mtime_ = 0;
  std::function<void()> ui_notify_;
};

// 工作树管理工具组：提供 enter_worktree / exit_worktree 隔离分支切换能力
class EnterWorktreeTool final : public agent::ITool {
public:
  explicit EnterWorktreeTool(std::shared_ptr<WorktreeServiceImpl> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "enter_worktree",
        "Change this session's working directory to an isolated Git worktree under .agents/worktrees/<branch> (creating a new branch and worktree if not present).",
        {{"type", "object"},
         {"properties", {
             {"name", {{"type", "string"}, {"description", "Branch/worktree name (may contain '/', e.g. feat/login-retry)."}}},
             {"from", {{"type", "string"}, {"description", "Optional base commit, branch, or tag (defaults to HEAD)."}}},
         }}},
    };
  }

  bool isMutating() const noexcept override { return true; }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string name = llm::jsonStrOr(args, "name");
    const std::string from = llm::jsonStrOr(args, "from");
    const bool has_emitter = static_cast<bool>(ctx.emit_session_event);
    auto r = svc_->enterWorktreeImpl(ctx.session_id, ctx.workspace_root, name, from, has_emitter, ctx.stop);
    if (!r) return {r.error().message, true, std::nullopt};

    const auto& info = r.value();
    if (ctx.emit_session_event) {
      if (info.created) {
        ctx.emit_session_event("plugin:worktree/created",
                               makeCreatedPayload(info.worktree_path, info.branch, info.base_commit, info.repo_root));
      } else {
        nlohmann::json entered_payload = {{"path", info.worktree_path}, {"repositoryRoot", info.repo_root}};
        if (!info.branch.empty()) entered_payload["branch"] = info.branch;
        ctx.emit_session_event("plugin:worktree/entered", std::move(entered_payload));
      }
    }

    nlohmann::json payload = {
        {"cardType", "worktree"}, {"path", info.worktree_path}, {"branch", info.branch},
        {"baseCommit", info.base_commit}, {"repositoryRoot", info.repo_root}, {"created", info.created},
    };
    return {payload.dump(2), false, payload};
  }

private:
  std::shared_ptr<WorktreeServiceImpl> svc_;
};

class ExitWorktreeTool final : public agent::ITool {
public:
  explicit ExitWorktreeTool(std::shared_ptr<WorktreeServiceImpl> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "exit_worktree",
        "Leave the active Git worktree and return this session's working directory to the source repository checkout.",
        {{"type", "object"}, {"properties", nlohmann::json::object()}},
    };
  }

  bool isMutating() const noexcept override { return true; }

  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    bool live_updated = false;
    auto r = svc_->exitWorktreeImpl(ctx.session_id, &live_updated);
    if (!r) return {r.error().message, true, std::nullopt};
    const auto& info = r.value();
    if (!live_updated && ctx.emit_session_event && !info.repo_root.empty()) {
      nlohmann::json ev_data = {{"cwd", info.repo_root}};
      if (ctx.world && ctx.world->isRemote()) {
        ev_data["host"] = {{"id", ctx.world->worldId()}, {"cwd", ctx.world->workspaceRoot()}};
      }
      ctx.emit_session_event("workspace-root/change", std::move(ev_data));
    }
    nlohmann::json payload = {
        {"cardType", "worktree"},
        {"path", info.worktree_path},
        {"branch", info.branch},
        {"baseCommit", info.base_commit},
        {"repositoryRoot", info.repo_root},
    };
    return {payload.dump(2), false, payload};
  }

private:
  std::shared_ptr<WorktreeServiceImpl> svc_;
};

class WorktreePlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (svc_) {
      svc_->setRetainOnArchive(llm::jsonBoolOr(new_config, "retain_on_archive", false));
    }
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    auto svc = std::make_shared<WorktreeServiceImpl>(
        ctx.dshHome(), ctx.worldRegistryPtr(), ctx.sessionManagerPtr(), ctx.sessionStorePtr(), ctx.threadPool());
    svc_ = svc;
    svc->setRetainOnArchive(llm::jsonBoolOr(ctx.config(), "retain_on_archive", false));
    ctx.defer([svc]() { svc->shutdownAndDrain(); });

    ctx.provideService<WorktreeService>(svc);
    ctx.registerTool(std::make_shared<EnterWorktreeTool>(svc));
    ctx.registerTool(std::make_shared<ExitWorktreeTool>(svc));

    ctx.on<agent::SessionDisposedNotice>([svc](const agent::SessionDisposedNotice& ev) {
      svc->onSessionDisposed(ev.session_id);
    });
    ctx.on<agent::SessionCreatedNotice>([svc](const agent::SessionCreatedNotice& ev) {
      svc->onSessionCreated(ev.session_id, ev.is_subagent);
    });
    svc->pollWorkspaceArchiveChanges();

    agent::SlashCommandSpec cmd;
    cmd.name = "worktree";
    cmd.summary_zh = "创建/进入或退出隔离 Git 工作树（/worktree <name> 或 /worktree exit）";
    cmd.summary_en = "Enter or exit an isolated Git worktree (/worktree <name> | exit)";
    cmd.usage_hint = "/worktree [branch-name | exit]";
    ctx.registerSlashCommand(std::move(cmd), [svc](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
      if (inv.raw_args == "exit" || inv.raw_args == "leave") {
        auto r = svc->exitWorktree(inv.session.session_id);
        if (!r) return r.error();
        return agent::SlashCommandOutcome{
            agent::SlashCommandOutcome::Kind::HandledLocally,
            "已退出工作树并回到源仓库: " + r.value().repo_root};
      }
      auto r = svc->enterWorktree(inv.session.session_id, inv.session.workspace_uri, inv.raw_args, {});
      if (!r) return r.error();
      return agent::SlashCommandOutcome{
          agent::SlashCommandOutcome::Kind::HandledLocally,
          "已切换会话至隔离工作树 [" + r.value().branch + "]: " + r.value().worktree_path};
    });

    return Result<void>::success();
  }

private:
  std::shared_ptr<WorktreeServiceImpl> svc_;
};

}  // namespace

void registerWorktreePlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "worktree";
  m.package_name = "@deepseek-ai/dsh-experimental-worktree";
  m.name_zh = "Git 工作树运行时";
  m.name_en = "Git Worktrees Runtime";
  m.desc_zh = "为变更请求与工作树套件提供 .agents/worktrees 隔离分支检出与归档清理服务。";
  m.desc_en = "Internal Git worktree isolation and archive reclamation runtime for the Forge bundle.";
  m.icon = "git-branch";
  m.experimental = true;
  m.listed_by_default = false;
  m.hidden_from_manager = true;
  m.default_enabled = false;
  m.config_schema = {
      {"retain_on_archive", "归档会话时保留工作树", "Keep worktrees when archiving sessions",
       "开启后归档会话时不自动清理其创建的干净工作树检出目录",
       "Keep clean worktree checkouts created by a session when archiving it",
       ConfigFieldKind::Bool, false, 0, 0, {}},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<WorktreePlugin>(); });
}

}  // namespace dsh::plugin
