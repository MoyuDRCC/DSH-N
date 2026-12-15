#include "plugin/services/forge_service.h"
#include "plugin/services/worktree_service.h"
#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/forge_glab_hosts.h"

#include "base/time_utils.h"
#include "exec/world/world_registry.h"
#include "llm/types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

namespace {

std::string trimStr(std::string_view sv) {
  size_t b = 0;
  size_t e = sv.size();
  while (b < e && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

std::string lowerStr(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string upperStr(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

bool isHexCommitSha(std::string_view s) noexcept {
  if (s.size() != 40 && s.size() != 64) return false;
  for (unsigned char c : s) {
    if (!std::isxdigit(c)) return false;
  }
  return true;
}

std::string urlEncodeProjectSlug(std::string_view slug) {
  std::string out;
  out.reserve(slug.size() + 8);
  for (unsigned char c : slug) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
      out.push_back(static_cast<char>(c));
    } else if (c == '/') {
      out += "%2F";
    }
  }
  return out;
}

// 从 GitHub Actions 检查详情 URL 中提取数字 workflow run ID（.../actions/runs/<id>...）
std::string extractGithubWorkflowRunId(std::string_view url) {
  constexpr std::string_view kMarker = "/actions/runs/";
  const size_t pos = url.find(kMarker);
  if (pos == std::string_view::npos) return {};
  size_t i = pos + kMarker.size();
  size_t end = i;
  while (end < url.size() && std::isdigit(static_cast<unsigned char>(url[end]))) ++end;
  return end > i ? std::string(url.substr(i, end - i)) : std::string{};
}

std::string normalizeCheckState(std::string_view raw) {
  const std::string s = lowerStr(raw);
  if (s == "success" || s == "passed" || s == "completed_success") return "success";
  if (s == "failure" || s == "failed" || s == "error" || s == "timed_out" ||
      s == "action_required" || s == "startup_failure" || s == "canceled" || s == "cancelled") {
    return "failure";
  }
  if (s == "pending" || s == "in_progress" || s == "queued" || s == "running" ||
      s == "waiting" || s == "created" || s == "preparing") {
    return "pending";
  }
  return "neutral";
}

// 解析 GitLab MR notes JSON 数组并填充至 ForgePrView::comments（过滤系统状态自动备注）
void parseGitLabNotesArray(const nlohmann::json& arr, std::vector<ForgeReviewCommentItem>& out_comments) {
  if (!arr.is_array()) return;
  for (const auto& note : arr) {
    if (!note.is_object() || llm::jsonBoolOr(note, "system", false)) continue;
    const std::string body = trimStr(llm::jsonStrOr(note, "body"));
    if (body.empty()) continue;

    ForgeReviewCommentItem cm;
    if (note.contains("id")) {
      if (note["id"].is_number_integer()) cm.id = std::to_string(note["id"].get<int64_t>());
      else if (note["id"].is_string()) cm.id = note["id"].get<std::string>();
    }
    if (note.contains("author") && note["author"].is_object()) {
      const auto& au = note["author"];
      cm.author = llm::jsonStrOr(au, "username", llm::jsonStrOr(au, "name", "reviewer"));
    }
    if (note.contains("position") && note["position"].is_object()) {
      const auto& pos = note["position"];
      cm.path = llm::jsonStrOr(pos, "new_path", llm::jsonStrOr(pos, "old_path"));
      cm.line = llm::jsonIntOr(pos, "new_line", llm::jsonIntOr(pos, "old_line", 0));
    }
    cm.body = body;
    cm.created_at = llm::jsonStrOr(note, "created_at");
    cm.resolved = llm::jsonBoolOr(note, "resolved", false);
    out_comments.push_back(std::move(cm));
  }
}

// 按目标执行世界（本地 PowerShell / POSIX Shell）构造单引号字面量参数，阻断命令注入
std::string shellSingleQuote(std::string_view s, bool is_remote) {
  std::string out = "'";
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\'') {
#if defined(_WIN32)
      out += is_remote ? "'\\''" : "''";
#else
      (void)is_remote;
      out += "'\\''";
#endif
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

std::string gitSafePrefix(bool is_remote) {
#if defined(_WIN32)
  if (!is_remote) {
    return "git -c core.hooksPath=NUL -c core.fsmonitor=false ";
  }
#else
  (void)is_remote;
#endif
  return "git -c core.hooksPath=/dev/null -c core.fsmonitor=false ";
}

ForgePrView fetchForgeSnapshotSync(agent::IExecutionWorld& world,
                                   const std::vector<std::string>& admitted_glab_hosts,
                                   std::stop_token stop,
                                   std::optional<ParsedChangeRequestUrl> explicit_url = std::nullopt) {
  ForgePrView out;
  out.fetched_at_ms = nowEpochMs();

  std::optional<ParsedRemoteRepo> repo;
  std::string current_head;
  if (explicit_url.has_value()) {
    repo = ParsedRemoteRepo{explicit_url->forge_kind, explicit_url->host, explicit_url->slug};
  } else {
    agent::ProcessRequest rem_req;
    rem_req.command = gitSafePrefix(world.isRemote()) + "remote get-url origin";
    rem_req.timeout_ms = 8'000;
    rem_req.allow_network = false;
    auto rem_res = world.runCommand(rem_req, stop);
    if (!rem_res || rem_res->exit_code != 0) {
      out.readiness = ForgePrView::Readiness::NotGitRepo;
      out.status_message = "Current workspace has no Git 'origin' remote.";
      return out;
    }

    repo = parseGitRemoteOrigin(rem_res->stdout_text, admitted_glab_hosts);
    if (!repo.has_value()) {
      out.readiness = ForgePrView::Readiness::NotGitRepo;
      out.status_message = "Unable to parse Git remote URL: " + trimStr(rem_res->stdout_text);
      return out;
    }
    // 显式读取当前检出分支作为目标 head，避免 worktree 或切换分支时基准错位
    agent::ProcessRequest head_req;
    head_req.command = gitSafePrefix(world.isRemote()) + "rev-parse --abbrev-ref HEAD";
    head_req.timeout_ms = 3'000;
    head_req.allow_network = false;
    if (auto hr = world.runCommand(head_req, stop); hr && hr->exit_code == 0) {
      const std::string br = trimStr(hr->stdout_text);
      if (!br.empty() && br != "HEAD") {
        current_head = br;
        out.head_branch = br;
      }
    }
  }
  out.forge_kind = repo->forge_kind;
  out.host = repo->host;
  out.repo_slug = repo->slug;

  const bool remote_world = world.isRemote();
  if (repo->forge_kind == "github") {
    const std::string gh_repo = (repo->host != "github.com") ? (repo->host + "/" + repo->slug) : repo->slug;
    const std::string gh_signin = (repo->host != "github.com")
                                      ? ("gh auth login --hostname " + repo->host)
                                      : std::string{"gh auth login"};
    agent::ProcessRequest pr_req;
    pr_req.command = "gh pr view ";
    if (explicit_url.has_value()) {
      pr_req.command += std::to_string(explicit_url->number) + " ";
    } else if (!current_head.empty()) {
      pr_req.command += shellSingleQuote(current_head, remote_world) + " ";
    }
    pr_req.command += "-R " + shellSingleQuote(gh_repo, remote_world) +
                      " --json number,title,url,state,isDraft,headRefName,headRefOid,baseRefName,"
                      "additions,deletions,mergeStateStatus,reviewDecision,statusCheckRollup,comments,reviews,files";
    pr_req.timeout_ms = 20'000;
    pr_req.allow_network = true;
    auto pr_res = world.runCommand(pr_req, stop);
    if (!pr_res) {
      out.readiness = ForgePrView::Readiness::Error;
      out.status_message = pr_res.error().message;
      return out;
    }
    if (pr_res->exit_code != 0) {
      const std::string err_l = lowerStr(pr_res->stderr_text + " " + pr_res->stdout_text);
      if (err_l.find("not recognized") != std::string::npos ||
          err_l.find("command not found") != std::string::npos ||
          (err_l.find("not found") != std::string::npos && err_l.find("gh") != std::string::npos &&
           err_l.find("pull request") == std::string::npos)) {
        out.readiness = ForgePrView::Readiness::CliUnavailable;
        out.sign_in_command = "winget install GitHub.cli";
        out.status_message = "GitHub CLI ('gh') is not installed. Install it and run '" + gh_signin + "'.";
      } else if (err_l.find("auth login") != std::string::npos ||
                 err_l.find("not logged into") != std::string::npos ||
                 err_l.find("authentication") != std::string::npos) {
        out.readiness = ForgePrView::Readiness::Unauthenticated;
        out.sign_in_command = gh_signin;
        out.status_message = "Run '" + gh_signin + "' to view Pull Request status and checks.";
      } else if (err_l.find("no pull requests found") != std::string::npos) {
        out.readiness = ForgePrView::Readiness::NoChangeRequest;
        out.status_message = "No open Pull Request found for the current branch.";
      } else {
        out.readiness = ForgePrView::Readiness::Error;
        out.status_message = trimStr(pr_res->stderr_text.empty() ? pr_res->stdout_text : pr_res->stderr_text);
      }
      return out;
    }

    try {
      auto j = nlohmann::json::parse(pr_res->stdout_text);
      out.readiness = ForgePrView::Readiness::Ready;
      out.number = llm::jsonIntOr(j, "number", 0);
      out.title = llm::jsonStrOr(j, "title");
      out.url = llm::jsonStrOr(j, "url");
      out.state = llm::jsonStrOr(j, "state", "OPEN");
      out.draft = llm::jsonBoolOr(j, "isDraft", false);
      out.head_branch = llm::jsonStrOr(j, "headRefName");
      out.head_sha = llm::jsonStrOr(j, "headRefOid");
      out.base_branch = llm::jsonStrOr(j, "baseRefName");
      out.additions = llm::jsonIntOr(j, "additions", 0);
      out.deletions = llm::jsonIntOr(j, "deletions", 0);
      out.merge_state = llm::jsonStrOr(j, "mergeStateStatus");
      out.review_decision = llm::jsonStrOr(j, "reviewDecision");

      bool any_fail = false;
      bool any_pend = false;
      if (j.contains("statusCheckRollup") && j["statusCheckRollup"].is_array()) {
        for (const auto& ck : j["statusCheckRollup"]) {
          if (!ck.is_object()) continue;
          ForgeCheckItem item;
          item.name = llm::jsonStrOr(ck, "name", llm::jsonStrOr(ck, "context", "check"));
          item.workflow = llm::jsonStrOr(ck, "workflowName");
          item.url = llm::jsonStrOr(ck, "detailsUrl", llm::jsonStrOr(ck, "targetUrl"));
          const std::string status = llm::jsonStrOr(ck, "status");
          const std::string concl = llm::jsonStrOr(ck, "conclusion", llm::jsonStrOr(ck, "state"));
          item.state = !concl.empty() ? normalizeCheckState(concl) : normalizeCheckState(status);
          if (item.state == "failure") any_fail = true;
          else if (item.state == "pending") any_pend = true;
          out.checks.push_back(std::move(item));
        }
      }
      out.checks_rollup = out.checks.empty()
                              ? "none"
                              : (any_fail ? "failure" : (any_pend ? "pending" : "success"));

      auto appendCommentObj = [&](const nlohmann::json& cj) {
        if (!cj.is_object()) return;
        const std::string body = trimStr(llm::jsonStrOr(cj, "body"));
        if (body.empty()) return;
        ForgeReviewCommentItem cm;
        cm.id = llm::jsonStrOr(cj, "id");
        if (cj.contains("author") && cj["author"].is_object()) {
          cm.author = llm::jsonStrOr(cj["author"], "login", "reviewer");
        }
        cm.path = llm::jsonStrOr(cj, "path");
        cm.line = llm::jsonIntOr(cj, "line", 0);
        cm.body = body;
        cm.created_at = llm::jsonStrOr(cj, "createdAt", llm::jsonStrOr(cj, "submittedAt"));
        out.comments.push_back(std::move(cm));
      };
      if (j.contains("reviews") && j["reviews"].is_array()) {
        for (const auto& rv : j["reviews"]) appendCommentObj(rv);
      }
      if (j.contains("comments") && j["comments"].is_array()) {
        for (const auto& cm : j["comments"]) appendCommentObj(cm);
      }
      if (j.contains("files") && j["files"].is_array()) {
        for (const auto& f : j["files"]) {
          if (!f.is_object()) continue;
          ForgeChangedFileItem fi;
          fi.path = llm::jsonStrOr(f, "path");
          fi.additions = llm::jsonIntOr(f, "additions", 0);
          fi.deletions = llm::jsonIntOr(f, "deletions", 0);
          if (!fi.path.empty()) out.changed_files.push_back(std::move(fi));
        }
      }
      // 按目标主机与仓库作用域拉取轻量 PR 列表（含作者与更新时间，支持状态/排序/作者筛选）
      agent::ProcessRequest list_req;
      list_req.command = "gh pr list -R " + shellSingleQuote(gh_repo, remote_world) +
                         " --state all --limit 25 --json number,title,headRefName,state,isDraft,author,url,updatedAt";
      list_req.timeout_ms = 10'000;
      list_req.allow_network = true;
      if (auto lr = world.runCommand(list_req, stop); lr && lr->exit_code == 0) {
        if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
          for (const auto& p : arr) {
            if (!p.is_object()) continue;
            ForgePrSummaryItem sm;
            sm.number = llm::jsonIntOr(p, "number", 0);
            sm.host = repo->host;
            sm.repo_slug = repo->slug;
            sm.title = llm::jsonStrOr(p, "title");
            sm.head_branch = llm::jsonStrOr(p, "headRefName");
            sm.state = llm::jsonStrOr(p, "state", "OPEN");
            if (p.contains("author") && p["author"].is_object()) {
              sm.author = llm::jsonStrOr(p["author"], "login");
            }
            sm.url = llm::jsonStrOr(p, "url");
            sm.updated_at = llm::jsonStrOr(p, "updatedAt");
            sm.draft = llm::jsonBoolOr(p, "isDraft", false);
            if (sm.number > 0) out.open_prs.push_back(std::move(sm));
          }
        }
      }
      return out;
    } catch (const std::exception& e) {
      out.readiness = ForgePrView::Readiness::Error;
      out.status_message = std::string("Failed parsing 'gh pr view' JSON: ") + e.what();
      return out;
    }
  }

  // GitLab ('glab')
  const std::string glab_signin = (repo->host != "gitlab.com")
                                      ? ("glab auth login --hostname " + repo->host)
                                      : std::string{"glab auth login"};
  agent::ProcessRequest mr_req;
  mr_req.command = "glab mr view ";
  if (explicit_url.has_value()) {
    mr_req.command += std::to_string(explicit_url->number) + " -R " +
                      shellSingleQuote(repo->host + "/" + repo->slug, remote_world) + " ";
  } else if (!current_head.empty()) {
    mr_req.command += shellSingleQuote(current_head, remote_world) + " ";
  }
  mr_req.command += "-F json";
  mr_req.timeout_ms = 20'000;
  mr_req.allow_network = true;
  auto mr_res = world.runCommand(mr_req, stop);
  if (!mr_res || mr_res->exit_code != 0) {
    const std::string err_l =
        mr_res ? lowerStr(mr_res->stderr_text + " " + mr_res->stdout_text) : std::string{};
    if (err_l.find("command not found") != std::string::npos ||
        err_l.find("not recognized") != std::string::npos) {
      out.readiness = ForgePrView::Readiness::CliUnavailable;
      out.sign_in_command = "winget install GLab.GLab";
      out.status_message = "GitLab CLI ('glab') is not installed. Install it and run '" + glab_signin + "'.";
    } else if (err_l.find("auth login") != std::string::npos ||
               err_l.find("401") != std::string::npos) {
      out.readiness = ForgePrView::Readiness::Unauthenticated;
      out.sign_in_command = glab_signin;
      out.status_message = "Run '" + glab_signin + "' to view Merge Request status.";
    } else {
      out.readiness = ForgePrView::Readiness::NoChangeRequest;
      out.status_message = "No open Merge Request found for the current branch.";
    }
    return out;
  }

  try {
    auto j = nlohmann::json::parse(mr_res->stdout_text);
    out.readiness = ForgePrView::Readiness::Ready;
    out.number = llm::jsonIntOr(j, "iid", 0);
    out.title = llm::jsonStrOr(j, "title");
    out.url = llm::jsonStrOr(j, "web_url");
    const std::string mr_st = lowerStr(llm::jsonStrOr(j, "state", "opened"));
    out.state = mr_st == "merged" ? "MERGED" : (mr_st == "closed" ? "CLOSED" : "OPEN");
    out.draft = llm::jsonBoolOr(j, "draft", llm::jsonBoolOr(j, "work_in_progress", false));
    out.head_branch = llm::jsonStrOr(j, "source_branch");
    out.base_branch = llm::jsonStrOr(j, "target_branch");
    out.head_sha = llm::jsonStrOr(j, "sha");

    const std::string dms = upperStr(llm::jsonStrOr(j, "detailed_merge_status", llm::jsonStrOr(j, "merge_status")));
    if (dms == "MERGEABLE" || dms == "CAN_BE_MERGED") out.merge_state = "CLEAN";
    else if (dms == "CONFLICT" || dms == "CANNOT_BE_MERGED") out.merge_state = "CONFLICTING";
    else if (!dms.empty()) out.merge_state = dms;
    if (llm::jsonBoolOr(j, "approved", false)) {
      out.review_decision = "APPROVED";
    }

    if (j.contains("head_pipeline") && j["head_pipeline"].is_object()) {
      const auto& hp = j["head_pipeline"];
      ForgeCheckItem ci;
      ci.name = "GitLab Pipeline #" + std::to_string(llm::jsonIntOr(hp, "id", 0));
      ci.state = normalizeCheckState(llm::jsonStrOr(hp, "status"));
      ci.url = llm::jsonStrOr(hp, "web_url");
      out.checks_rollup = ci.state;
      out.checks.push_back(std::move(ci));
    } else {
      out.checks_rollup = "none";
    }

    // 拉取 GitLab MR 讨论备注（优先走 projects/:id 占位符，回退 URL 编码项目路径）
    if (out.number > 0 && !stop.stop_requested()) {
      const bool remote = world.isRemote();
      agent::ProcessRequest notes_req;
      notes_req.command =
          "glab api " + shellSingleQuote("projects/:id/merge_requests/" + std::to_string(out.number) + "/notes?per_page=100", remote);
      notes_req.timeout_ms = 15'000;
      notes_req.allow_network = true;
      auto notes_res = world.runCommand(notes_req, stop);
      if (!notes_res || notes_res->exit_code != 0) {
        notes_req.command =
            "glab api " + shellSingleQuote("projects/" + urlEncodeProjectSlug(repo->slug) + "/merge_requests/" +
                                               std::to_string(out.number) + "/notes?per_page=100",
                                           remote);
        notes_res = world.runCommand(notes_req, stop);
      }
      if (notes_res && notes_res->exit_code == 0 && !notes_res->stdout_text.empty()) {
        try {
          parseGitLabNotesArray(nlohmann::json::parse(notes_res->stdout_text), out.comments);
        } catch (...) {
        }
      }
    }
    return out;
  } catch (const std::exception& e) {
    out.readiness = ForgePrView::Readiness::Error;
    out.status_message = std::string("Failed parsing 'glab mr view' JSON: ") + e.what();
    return out;
  }
}

// 服务端按过滤条件查询 GitHub PR / GitLab MR 列表（结果写入 ForgeService 的 8 项 LRU 缓存）
ForgePrListResult fetchForgePrListSync(agent::IExecutionWorld& world,
                                       const std::vector<std::string>& admitted_glab_hosts,
                                       const ForgePrListFilter& filter,
                                       std::stop_token stop,
                                       std::optional<ParsedRemoteRepo> explicit_repo = std::nullopt) {
  ForgePrListResult out;
  out.fetched_at_ms = nowEpochMs();
  std::optional<ParsedRemoteRepo> repo = std::move(explicit_repo);
  if (!repo.has_value()) {
    agent::ProcessRequest rem_req;
    rem_req.command = gitSafePrefix(world.isRemote()) + "remote get-url origin";
    rem_req.timeout_ms = 8'000;
    rem_req.allow_network = false;
    auto rem_res = world.runCommand(rem_req, stop);
    if (!rem_res || rem_res->exit_code != 0) {
      out.error = "Current workspace has no Git 'origin' remote.";
      return out;
    }
    repo = parseGitRemoteOrigin(rem_res->stdout_text, admitted_glab_hosts);
    if (!repo.has_value()) {
      out.error = "Unsupported Git remote URL.";
      return out;
    }
  }

  const bool remote_world = world.isRemote();
  const std::string st = upperStr(trimStr(filter.state));
  std::string author = trimStr(filter.author);
  if (!author.empty() && author.front() == '@') author.erase(author.begin());

  agent::ProcessRequest req;
  req.timeout_ms = 12'000;
  req.allow_network = true;

  if (repo->forge_kind == "github") {
    const std::string gh_repo = (repo->host != "github.com") ? (repo->host + "/" + repo->slug) : repo->slug;
    std::string gh_state = "open";
    if (st == "MERGED") gh_state = "merged";
    else if (st == "CLOSED") gh_state = "closed";
    else if (st == "ALL") gh_state = "all";

    req.command = "gh pr list -R " + shellSingleQuote(gh_repo, remote_world) + " --state " + gh_state + " --limit 30";
    if (!author.empty()) {
      req.command += " --author " + shellSingleQuote(author, remote_world);
    }
    req.command += " --json number,title,headRefName,state,isDraft,author,url,updatedAt";

    auto lr = world.runCommand(req, stop);
    if (!lr || lr->exit_code != 0) {
      out.error = lr ? trimStr(lr->stderr_text.empty() ? lr->stdout_text : lr->stderr_text) : lr.error().message;
      return out;
    }
    if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
      for (const auto& p : arr) {
        if (!p.is_object()) continue;
        ForgePrSummaryItem sm;
        sm.number = llm::jsonIntOr(p, "number", 0);
        sm.host = repo->host;
        sm.repo_slug = repo->slug;
        sm.title = llm::jsonStrOr(p, "title");
        sm.head_branch = llm::jsonStrOr(p, "headRefName");
        sm.state = llm::jsonStrOr(p, "state", "OPEN");
        if (p.contains("author") && p["author"].is_object()) {
          sm.author = llm::jsonStrOr(p["author"], "login");
        }
        sm.url = llm::jsonStrOr(p, "url");
        sm.updated_at = llm::jsonStrOr(p, "updatedAt");
        sm.draft = llm::jsonBoolOr(p, "isDraft", false);
        if (sm.number > 0) out.items.push_back(std::move(sm));
      }
    }
  } else {
    const std::string gl_repo = repo->host + "/" + repo->slug;
    req.command = "glab mr list -R " + shellSingleQuote(gl_repo, remote_world) + " --per-page 30 -F json";
    if (st == "MERGED") req.command += " --merged";
    else if (st == "CLOSED") req.command += " --closed";
    else if (st == "ALL") req.command += " --all";
    if (!author.empty()) {
      req.command += " --author " + shellSingleQuote(author, remote_world);
    }
    auto lr = world.runCommand(req, stop);
    if (!lr || lr->exit_code != 0) {
      out.error = lr ? trimStr(lr->stderr_text.empty() ? lr->stdout_text : lr->stderr_text) : lr.error().message;
      return out;
    }
    if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
      for (const auto& p : arr) {
        if (!p.is_object()) continue;
        ForgePrSummaryItem sm;
        sm.number = llm::jsonIntOr(p, "iid", 0);
        sm.host = repo->host;
        sm.repo_slug = repo->slug;
        sm.title = llm::jsonStrOr(p, "title");
        sm.head_branch = llm::jsonStrOr(p, "source_branch");
        const std::string raw_st = lowerStr(llm::jsonStrOr(p, "state", "opened"));
        sm.state = (raw_st == "merged") ? "MERGED" : (raw_st == "closed" ? "CLOSED" : "OPEN");
        if (p.contains("author") && p["author"].is_object()) {
          sm.author = llm::jsonStrOr(p["author"], "username", llm::jsonStrOr(p["author"], "name"));
        }
        sm.url = llm::jsonStrOr(p, "web_url");
        sm.updated_at = llm::jsonStrOr(p, "updated_at");
        sm.draft = llm::jsonBoolOr(p, "draft", llm::jsonBoolOr(p, "work_in_progress", false));
        if (sm.number > 0) out.items.push_back(std::move(sm));
      }
    }
  }

  const bool sort_oldest = (lowerStr(trimStr(filter.sort)) == "oldest");
  std::sort(out.items.begin(), out.items.end(), [&](const ForgePrSummaryItem& a, const ForgePrSummaryItem& b) {
    if (sort_oldest) return a.number < b.number;
    if (!a.updated_at.empty() && !b.updated_at.empty() && a.updated_at != b.updated_at) {
      return a.updated_at > b.updated_at;
    }
    return a.number > b.number;
  });
  return out;
}

// 在工作区执行 PR/MR 写操作（合并、取消草稿转就绪、重跑失败检查），返回失败说明（空串表示成功）
std::string runForgeWriteActionSync(agent::IExecutionWorld& world,
                                    const ForgePrView& prior,
                                    std::string_view action,
                                    std::string_view param,
                                    std::stop_token stop) {
  std::string kind = prior.forge_kind;
  if (kind.empty()) {
    agent::ProcessRequest rem_req;
    rem_req.command = gitSafePrefix(world.isRemote()) + "remote get-url origin";
    rem_req.timeout_ms = 8'000;
    rem_req.allow_network = false;
    auto rem = world.runCommand(rem_req, stop);
    if (rem && rem->exit_code == 0) {
      if (auto parsed = parseGitRemoteOrigin(rem->stdout_text)) kind = parsed->forge_kind;
    }
  }
  if (kind.empty()) return "Unable to detect GitHub/GitLab remote for workspace.";

  const bool remote_world = world.isRemote();
  const std::string num_arg = prior.number > 0 ? (" " + std::to_string(prior.number)) : std::string{};
  // 独立 URL 评审或跨仓库操作时显式附带 -R <repo>，避免脱离本地仓库目录时失败
  std::string repo_flag;
  if (!prior.repo_slug.empty()) {
    if (kind == "github") {
      const std::string gh_repo =
          (!prior.host.empty() && prior.host != "github.com") ? (prior.host + "/" + prior.repo_slug) : prior.repo_slug;
      repo_flag = " -R " + shellSingleQuote(gh_repo, remote_world);
    } else if (kind == "gitlab") {
      const std::string gl_repo =
          !prior.host.empty() ? (prior.host + "/" + prior.repo_slug) : prior.repo_slug;
      repo_flag = " -R " + shellSingleQuote(gl_repo, remote_world);
    }
  }
  auto execCli = [&](std::string cmd) -> Result<agent::ProcessResult> {
    agent::ProcessRequest req;
    req.command = std::move(cmd);
    req.timeout_ms = 30'000;
    req.allow_network = true;
    return world.runCommand(req, stop);
  };
  auto errText = [](const Result<agent::ProcessResult>& r) -> std::string {
    if (!r) return r.error().message;
    const std::string msg = trimStr(r->stderr_text.empty() ? r->stdout_text : r->stderr_text);
    return msg.empty() ? ("CLI exited with code " + std::to_string(r->exit_code)) : msg;
  };

  if (action == "merge") {
    const std::string m = param.empty() ? "merge" : lowerStr(param);
    if (kind == "gitlab") {
      std::string cmd = "glab mr merge" + num_arg + repo_flag + " -y";
      if (m == "squash") cmd += " --squash";
      else if (m == "rebase") cmd += " --rebase";
      if (isHexCommitSha(prior.head_sha)) cmd += " --sha " + prior.head_sha;
      auto r = execCli(std::move(cmd));
      return (!r || r->exit_code != 0) ? errText(r) : std::string{};
    }
    std::string flag = "--merge";
    if (m == "squash") flag = "--squash";
    else if (m == "rebase") flag = "--rebase";
    std::string cmd = "gh pr merge" + num_arg + repo_flag + " " + flag;
    if (isHexCommitSha(prior.head_sha)) cmd += " --match-head-commit " + prior.head_sha;
    auto r = execCli(std::move(cmd));
    return (!r || r->exit_code != 0) ? errText(r) : std::string{};
  }

  if (action == "ready") {
    std::string cmd = (kind == "gitlab") ? ("glab mr update" + num_arg + repo_flag + " --ready")
                                         : ("gh pr ready" + num_arg + repo_flag);
    auto r = execCli(std::move(cmd));
    return (!r || r->exit_code != 0) ? errText(r) : std::string{};
  }

  if (action == "rerun") {
    if (kind == "gitlab") {
      std::string pipe_id;
      for (const auto& ck : prior.checks) {
        if (const size_t hp = ck.name.find('#'); hp != std::string::npos) {
          std::string cand = trimStr(std::string_view(ck.name).substr(hp + 1));
          if (!cand.empty() && std::all_of(cand.begin(), cand.end(),
                                           [](unsigned char c) { return std::isdigit(c) != 0; })) {
            pipe_id = std::move(cand);
            break;
          }
        }
      }
      if (!pipe_id.empty()) {
        auto r = execCli("glab api -X POST " +
                         shellSingleQuote("projects/:id/pipelines/" + pipe_id + "/retry", world.isRemote()));
        if (r && r->exit_code == 0) return {};
      }
      auto r = execCli("glab ci retry");
      return (!r || r->exit_code != 0) ? errText(r) : std::string{};
    }

    // GitHub：提取所有失败检查所属的 workflow run ID 逐一重跑失败作业
    std::vector<std::string> run_ids;
    for (const auto& ck : prior.checks) {
      if (ck.state != "failure") continue;
      std::string rid = extractGithubWorkflowRunId(ck.url);
      if (!rid.empty() && std::find(run_ids.begin(), run_ids.end(), rid) == run_ids.end()) {
        run_ids.push_back(std::move(rid));
      }
    }
    if (run_ids.empty()) {
      std::string list_cmd = "gh run list --status failure --json databaseId --limit 5";
      if (!prior.head_branch.empty()) {
        list_cmd += " --branch " + shellSingleQuote(prior.head_branch, world.isRemote());
      }
      if (auto lr = execCli(std::move(list_cmd)); lr && lr->exit_code == 0) {
        try {
          auto arr = nlohmann::json::parse(lr->stdout_text);
          if (arr.is_array()) {
            for (const auto& item : arr) {
              const int64_t id_num = llm::jsonInt64Or(item, "databaseId", 0);
              if (id_num > 0) run_ids.push_back(std::to_string(id_num));
            }
          }
        } catch (...) {
        }
      }
    }
    if (run_ids.empty()) {
      auto r = execCli("gh run rerun --failed");
      return (!r || r->exit_code != 0) ? errText(r) : std::string{};
    }
    std::string first_err;
    for (const auto& rid : run_ids) {
      auto r = execCli("gh run rerun " + rid + " --failed");
      if ((!r || r->exit_code != 0) && first_err.empty()) first_err = errText(r);
    }
    return first_err;
  }

  if (action == "review") {
    const size_t bar = param.find('|');
    const std::string review_kind =
        (bar == std::string_view::npos) ? std::string(param) : std::string(param.substr(0, bar));
    const std::string body =
        (bar == std::string_view::npos) ? std::string{} : std::string(param.substr(bar + 1));
    if (prior.forge_kind == "gitlab") {
      if (review_kind == "approve") {
        auto r = execCli("glab mr approve" + num_arg + repo_flag);
        return (!r || r->exit_code != 0) ? errText(r) : std::string{};
      }
      if (!body.empty()) {
        auto r = execCli("glab mr note" + num_arg + repo_flag + " -m " + shellSingleQuote(body, world.isRemote()));
        return (!r || r->exit_code != 0) ? errText(r) : std::string{};
      }
      return "Review comment body is required.";
    }
    std::string flag = "--comment";
    if (review_kind == "approve") flag = "--approve";
    else if (review_kind == "request-changes") flag = "--request-changes";
    std::string cmd = "gh pr review" + num_arg + repo_flag + " " + flag;
    if (!body.empty()) cmd += " --body " + shellSingleQuote(body, world.isRemote());
    auto r = execCli(std::move(cmd));
    return (!r || r->exit_code != 0) ? errText(r) : std::string{};
  }
  if (action == "checkout") {
    const std::string cmd = (prior.forge_kind == "gitlab")
                                ? ("glab mr checkout " + std::string(param) + repo_flag)
                                : ("gh pr checkout " + std::string(param) + repo_flag);
    auto r = execCli(cmd);
    return (!r || r->exit_code != 0) ? errText(r) : std::string{};
  }
  return "Unsupported forge action: " + std::string(action);
}

class ForgeBuiltinPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    if (auto wt = worktree_svc_.lock()) {
      wt->setRetainOnArchive(llm::jsonBoolOr(new_cfg, "retain_on_archive", false));
    }
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    worktree_svc_ = ctx.service<WorktreeService>();
    if (auto wt = worktree_svc_.lock()) {
      wt->setRetainOnArchive(llm::jsonBoolOr(ctx.config(), "retain_on_archive", false));
    }

    struct RefreshCoord {
      std::mutex mu;
      std::condition_variable cv;
      std::stop_source stop_src;
      bool stopped = false;
      size_t active_tasks = 0;
      std::unordered_set<std::string> inflight_workspaces;
    };

    auto svc = std::make_shared<ForgeService>();
    auto coord = std::make_shared<RefreshCoord>();
    auto* pool = ctx.threadPool();
    auto worlds = ctx.worldRegistryPtr();
    std::weak_ptr<ForgeService> weak_svc = svc;

    svc->bindRefreshImpl([weak_svc, coord, pool, worlds](std::string session_id, std::string workspace_utf8) {
      if (!worlds || workspace_utf8.empty()) return;
      auto live_svc = weak_svc.lock();
      if (!live_svc) return;

      {
        std::scoped_lock lk(coord->mu);
        if (coord->stopped || !coord->inflight_workspaces.insert(workspace_utf8).second) {
          return;
        }
        ++coord->active_tasks;
      }

      ForgePrView loading = live_svc->snapshotForWorkspace(workspace_utf8);
      loading.readiness = ForgePrView::Readiness::Loading;
      live_svc->publishSnapshot(workspace_utf8, std::move(loading));

      std::shared_ptr<void> task_guard(nullptr, [coord, ws = workspace_utf8](void*) noexcept {
        {
          std::scoped_lock lk(coord->mu);
          coord->inflight_workspaces.erase(ws);
          if (coord->active_tasks > 0) --coord->active_tasks;
        }
        coord->cv.notify_all();
      });

      const auto stop_tok = coord->stop_src.get_token();
      auto job = [weak_svc, worlds, stop_tok,
                  guard = std::move(task_guard),
                  sid = std::move(session_id),
                  ws = std::move(workspace_utf8)]() {
        if (stop_tok.stop_requested()) return;
        auto target_svc = weak_svc.lock();
        if (!target_svc) return;

        // 运行期探测本地 glab 已登录自建主机（仅驻留内存服务，绝不写入 cordis.patch.yml）
        std::vector<std::string> hosts = target_svc->admittedGlabHosts();
        if (hosts.empty()) {
          const auto probed = probeGlabSignedInHosts(stop_tok);
          hosts = mergeAdmittedGlabHosts(hosts, probed);
          if (!hosts.empty()) target_svc->setAdmittedGlabHosts(hosts);
        }

        // 支持 "url:<pr-or-mr-url>" 独立评审链接拉取
        if (ws.starts_with("url:")) {
          const std::string_view raw_url = std::string_view(ws).substr(4);
          auto parsed = parseChangeRequestUrl(raw_url);
          if (!parsed) {
            ForgePrView err_v;
            err_v.readiness = ForgePrView::Readiness::Error;
            err_v.status_message = "Unsupported PR / MR URL format: " + std::string(raw_url);
            target_svc->publishSnapshot(ws, std::move(err_v));
            return;
          }
          auto world = worlds->resolve(sid, {});
          if (!world) return;
          auto fetched = fetchForgeSnapshotSync(*world, hosts, stop_tok, std::move(parsed));
          if (!stop_tok.stop_requested()) target_svc->publishSnapshot(ws, std::move(fetched));
          return;
        }

        auto world = worlds->resolve(sid, ws);
        if (!world) return;
        auto fetched = fetchForgeSnapshotSync(*world, hosts, stop_tok);
        if (stop_tok.stop_requested()) return;
        target_svc->publishSnapshot(ws, std::move(fetched));
      };
      if (pool) pool->post(std::move(job));
      else job();
    });

    svc->bindListImpl([weak_svc, coord, pool, worlds](std::string session_id,
                                                      std::string workspace_utf8,
                                                      ForgePrListFilter filter) {
      if (!worlds || workspace_utf8.empty()) return;
      auto live_svc = weak_svc.lock();
      if (!live_svc) return;
      const std::string inflight_key = "list:" + workspace_utf8 + ":" + filter.cacheKey();
      {
        std::scoped_lock lk(coord->mu);
        if (coord->stopped || !coord->inflight_workspaces.insert(inflight_key).second) return;
        ++coord->active_tasks;
      }
      ForgePrListResult loading = live_svc->prListSnapshot(workspace_utf8, filter);
      loading.loading = true;
      live_svc->publishPrList(workspace_utf8, filter, std::move(loading));

      std::shared_ptr<void> task_guard(nullptr, [coord, inflight_key](void*) noexcept {
        {
          std::scoped_lock lk(coord->mu);
          coord->inflight_workspaces.erase(inflight_key);
          if (coord->active_tasks > 0) --coord->active_tasks;
        }
        coord->cv.notify_all();
      });

      const auto stop_tok = coord->stop_src.get_token();
      auto job = [weak_svc, worlds, stop_tok,
                  guard = std::move(task_guard),
                  sid = std::move(session_id),
                  ws = std::move(workspace_utf8),
                  flt = std::move(filter)]() {
        if (stop_tok.stop_requested()) return;
        auto target_svc = weak_svc.lock();
        if (!target_svc) return;
        std::optional<ParsedRemoteRepo> explicit_repo;
        std::string resolve_ws = ws;
        if (ws.starts_with("url:")) {
          if (auto parsed = parseChangeRequestUrl(std::string_view(ws).substr(4))) {
            explicit_repo = ParsedRemoteRepo{parsed->forge_kind, parsed->host, parsed->slug};
          }
          resolve_ws.clear();
        }
        auto world = worlds->resolve(sid, resolve_ws);
        if (!world) return;
        auto res = fetchForgePrListSync(*world, target_svc->admittedGlabHosts(), flt, stop_tok, std::move(explicit_repo));
        if (!stop_tok.stop_requested()) target_svc->publishPrList(ws, flt, std::move(res));
      };
      if (pool) pool->post(std::move(job));
      else job();
    });

    svc->bindActionImpl([weak_svc, coord, pool, worlds](std::string workspace_utf8,
                                                        std::string action,
                                                        std::string param,
                                                        std::string* err) -> bool {
      if (workspace_utf8.empty()) {
        if (err) *err = "Workspace path is empty.";
        return false;
      }
      if (!worlds) {
        if (err) *err = "Execution world registry is unavailable.";
        return false;
      }
      auto live_svc = weak_svc.lock();
      if (!live_svc) {
        if (err) *err = "Forge service is inactive.";
        return false;
      }

      {
        std::scoped_lock lk(coord->mu);
        if (coord->stopped) {
          if (err) *err = "Forge plugin is shutting down.";
          return false;
        }
        ++coord->active_tasks;
      }

      ForgePrView cur = live_svc->snapshotForWorkspace(workspace_utf8);
      cur.action_busy = true;
      cur.last_action_error.clear();
      live_svc->publishSnapshot(workspace_utf8, cur);

      std::shared_ptr<void> task_guard(nullptr, [coord](void*) noexcept {
        {
          std::scoped_lock lk(coord->mu);
          if (coord->active_tasks > 0) --coord->active_tasks;
        }
        coord->cv.notify_all();
      });

      const auto stop_tok = coord->stop_src.get_token();
      auto resolveRefresh = [](agent::IExecutionWorld& w, const std::string& ws_key,
                               const std::vector<std::string>& hosts, std::stop_token tok) -> ForgePrView {
        if (ws_key.starts_with("url:")) {
          return fetchForgeSnapshotSync(w, hosts, tok, parseChangeRequestUrl(std::string_view(ws_key).substr(4)));
        }
        return fetchForgeSnapshotSync(w, hosts, tok);
      };
      if (!pool) {
        auto world = worlds->resolve({}, workspace_utf8.starts_with("url:") ? std::string{} : workspace_utf8);
        if (!world) {
          if (err) *err = "Cannot resolve execution world for workspace.";
          return false;
        }
        const std::string act_err = runForgeWriteActionSync(*world, cur, action, param, stop_tok);
        auto refreshed = resolveRefresh(*world, workspace_utf8, live_svc->admittedGlabHosts(), stop_tok);
        refreshed.action_busy = false;
        refreshed.last_action_error = act_err;
        live_svc->publishSnapshot(workspace_utf8, std::move(refreshed));
        if (!act_err.empty()) {
          if (err) *err = act_err;
          return false;
        }
        return true;
      }

      pool->post([weak_svc, worlds, stop_tok, cur, resolveRefresh,
                  guard = std::move(task_guard),
                  ws = std::move(workspace_utf8),
                  act = std::move(action),
                  prm = std::move(param)]() {
        if (stop_tok.stop_requested()) return;
        auto world = worlds->resolve({}, ws.starts_with("url:") ? std::string{} : ws);
        if (!world) return;
        const std::string act_err = runForgeWriteActionSync(*world, cur, act, prm, stop_tok);
        if (stop_tok.stop_requested()) return;
        const auto hosts = weak_svc.lock() ? weak_svc.lock()->admittedGlabHosts() : std::vector<std::string>{};
        auto refreshed = resolveRefresh(*world, ws, hosts, stop_tok);
        refreshed.action_busy = false;
        refreshed.last_action_error = act_err;
        if (auto target_svc = weak_svc.lock()) {
          target_svc->publishSnapshot(ws, std::move(refreshed));
        }
      });
      return true;
    });

    ctx.defer([svc, coord]() {
      svc->bindRefreshImpl(nullptr);
      svc->bindListImpl(nullptr);
      svc->bindActionImpl(nullptr);
      {
        std::scoped_lock lk(coord->mu);
        coord->stopped = true;
      }
      coord->stop_src.request_stop();
      {
        std::unique_lock lk(coord->mu);
        coord->cv.wait(lk, [&]() { return coord->active_tasks == 0; });
      }
    });

    ctx.provideService<ForgeService>(svc);

    // 当终端执行 git push / gh pr / glab mr 后自动静默刷新 PR/MR 快照
    ctx.intercept<agent::ToolPostExecuteContext>(
        [svc](agent::ToolPostExecuteContext& post, const std::function<void()>& next) {
          next();
          if ((post.tool_name == "bash" || post.tool_name == "pwsh") &&
              !post.result.is_error && post.parsed_args.is_object()) {
            const std::string cmd = llm::jsonStrOr(post.parsed_args, "command");
            if (cmd.find("git push") != std::string::npos ||
                cmd.find("gh pr") != std::string::npos ||
                cmd.find("glab mr") != std::string::npos) {
              svc->requestRefresh(post.session.session_id, post.session.workspace_uri);
            }
          }
        });

    // 通过 PluginContext 注册 /pr 斜杠指令，确保单组件开关 command:/pr 生效
    ctx.registerSlashCommand(
        {"pr", "forge", "检查当前分支 PR/MR 的 CI 检查与评审意见",
         "Inspect current branch PR/MR checks and review comments", "/pr"},
        [svc](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
          svc->requestRefresh(inv.session.session_id, inv.session.workspace_uri);
          return agent::SlashCommandOutcome{
              agent::SlashCommandOutcome::Kind::SubmitPrompt,
              "Inspect the current branch's Pull Request / Merge Request status, CI check failures, and "
              "unresolved review comments, and summarize actionable fixes." +
                  (inv.raw_args.empty() ? std::string{} : ("\nAdditional focus: " + inv.raw_args)),
          };
        });

    return Result<void>::success();
  }

private:
  std::weak_ptr<WorktreeService> worktree_svc_;
};

constexpr const char* kForgeDetailZh = R"MD(## 功能说明

集中提供 **代码变更请求（GitHub PR / GitLab MR）** 侧栏跟踪与 **隔离 Git 工作树（Worktree）** 任务管理：

- **GitHub PR 与 GitLab MR 协同**：自动关联当前分支的变更请求，实时展示草稿/可合并状态、CI 流水线检查、代码评审讨论串，并支持直接执行合并、标记就绪与重跑失败检查。
- **独立工作树隔离**：提供 `enter_worktree` 与 `exit_worktree` 工具，在仓库 `.agents/worktrees/<branch>` 下创建独立分支检出并写入 `.git/info/exclude`，确保多个会话并行开发互不干扰且不污染 `git status`。
- **归档自动回收**：归档会话时默认自动清理其创建的干净未引用工作树（可在上方配置中开启“归档会话时保留工作树”以保留所有检出目录）。

> GitHub 功能需在本机安装 `gh` 并执行 `gh auth login`；GitLab 功能需在本机安装 `glab` 并执行 `glab auth login`。
)MD";

constexpr const char* kForgeDetailEn = R"MD(## Overview

Combines **GitHub PR / GitLab MR change request tracking** with **isolated Git worktrees**:

- **GitHub PRs & GitLab MRs**: Follow CI check runs, pipelines, mergeability, and review discussions beside your conversation, send review feedback to the agent, or merge, mark ready, and rerun failed checks.
- **Isolated Git worktrees**: Provides `enter_worktree` and `exit_worktree` tools backed by `<repo>/.agents/worktrees/<branch>` (automatically excluded via `.git/info/exclude`) so parallel tasks stay isolated without dirtying `git status`.
- **Archive cleanup**: Clean, unreferenced worktrees created by a session are reclaimed automatically when archiving the session unless **Keep worktrees when archiving sessions** is enabled.

> GitHub features require `gh` installed and signed in (`gh auth login`). GitLab features require `glab` installed and signed in (`glab auth login`).
)MD";

}  // namespace

void registerForgePlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "forge";
  m.package_name = "@deepseek-ai/dsh-experimental-forge-bundle";
  m.name_zh = "变更请求与工作树";
  m.name_en = "Change requests & worktrees";
  m.desc_zh =
      "在会话侧栏集中跟踪关联的代码变更请求，支持 GitHub PR 以及 GitLab MR：查看检查状态、评审意见与代码差异，"
      "并把修改建议交给智能体继续处理。也可查看本地改动，用独立工作树隔离任务。GitHub 功能需要本机安装 gh 并登录。"
      "GitLab 合并请求需要本机安装 glab 并登录。";
  m.desc_en =
      "Keep linked change requests beside your conversation, both GitHub pull requests and GitLab merge requests: "
      "follow checks and reviews, inspect diffs, and send feedback to the agent. Review local changes and use a "
      "separate worktree to isolate each task. GitHub features require the gh CLI installed and signed in on the host. "
      "GitLab merge requests require the glab CLI signed in on the host.";
  m.detail_zh = kForgeDetailZh;
  m.detail_en = kForgeDetailEn;
  m.icon = "forge";
  m.experimental = true;
  m.listed_by_default = true;
  m.default_enabled = false;
  m.depends_on = {"worktree"};
  m.config_schema = {
      {"retain_on_archive",
       "归档会话时保留工作树",
       "Keep worktrees when archiving sessions",
       "开启后归档会话时不自动清理其创建的干净工作树检出目录",
       "Keep clean worktree checkouts created by a session when archiving it",
       ConfigFieldKind::Bool,
       false,
       0,
       0,
       {}},
  };
  m.declared_components = {
      {"tool", "enter_worktree", "Create or enter an isolated Git worktree for the current session", true, true,
       "为当前会话创建或进入隔离的 Git 工作树"},
      {"tool", "exit_worktree", "Leave the active Git worktree and return to the source checkout", true, true,
       "退出当前 Git 工作树并回到源仓库目录"},
      {"command", "/pr", "Inspect current branch PR/MR checks and review comments", true, true,
       "检查当前分支 PR/MR 的 CI 检查与评审意见"},
      {"service", "forge-github", "GitHub Pull Request checks, review threads, and merge actions via gh CLI", true, false,
       "通过 gh CLI 提供 GitHub PR 检查、评审讨论与合并操作"},
      {"service", "forge-gitlab", "GitLab Merge Request pipelines, discussions, and merge actions via glab CLI", true, false,
       "通过 glab CLI 提供 GitLab MR 流水线、讨论与合并操作"},
      {"service", "forge-pr-panel", "Change requests & worktrees workbench panel", true, false,
       "变更请求与工作树侧栏面板"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ForgeBuiltinPlugin>(); });
}

}  // namespace dsh::plugin
