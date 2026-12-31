#include "plugin/services/forge_service.h"
#include "plugin/services/worktree_service.h"
#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/forge_gitlab_client.h"

#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/world/world_registry.h"
#include "llm/types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

namespace {

struct ForgeAsyncCoord {
  std::mutex mu;
  std::condition_variable cv;
  std::stop_source stop_src;
  bool stopped = false;
  size_t active_tasks = 0;
  std::unordered_set<std::string> inflight_keys;
  std::unordered_set<std::string> persisted_bindings;
  std::unordered_map<std::string, int64_t> last_turn_refresh_ms;
  // 缓存每个工作区键（含 url:<pr_url>）关联的会话 ID，供异步动作解析 SSH/Worktree 世界
  std::unordered_map<std::string, std::string> ws_session_ids;
  // 记住会话的常规工作区路径；按 URL 拉取快照时若会话世界尚未绑定，用该路径而非进程当前目录创建世界
  std::unordered_map<std::string, std::string> session_workspaces;
};

// 快速判断工作区是否位于 Git 仓库内（远程工作区交由后台 World 判定，本地向上探测 .git）
bool isLikelyGitWorkspace(std::string_view ws) {
  if (ws.empty() || ws.starts_with("url:")) return false;
  if (ws.starts_with("ssh://")) return true;
  std::error_code ec;
  std::filesystem::path dir(utf::utf8ToWide(ws));
  for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
    if (std::filesystem::exists(dir / ".git", ec)) return true;
    const auto parent = dir.parent_path();
    if (parent == dir) break;
    dir = parent;
  }
  return false;
}

// 统一登记异步任务与去重键，停用时由 cv 阻塞等待全部任务收敛
template <typename OnAccepted, typename Fn>
bool postForgeTask(const std::shared_ptr<ForgeAsyncCoord>& coord,
                   ThreadPool* pool,
                   const std::string& dedup_key,
                   OnAccepted&& on_accepted,
                   Fn&& fn) {
  {
    std::scoped_lock lk(coord->mu);
    if (coord->stopped) return false;
    if (!dedup_key.empty() && !coord->inflight_keys.insert(dedup_key).second) return false;
    ++coord->active_tasks;
  }
  on_accepted();
  std::shared_ptr<void> guard(nullptr, [coord, key = dedup_key](void*) noexcept {
    {
      std::scoped_lock lk(coord->mu);
      if (!key.empty()) coord->inflight_keys.erase(key);
      if (coord->active_tasks > 0) --coord->active_tasks;
    }
    coord->cv.notify_all();
  });
  auto wrapped = [g = std::move(guard), f = std::forward<Fn>(fn)]() mutable { f(); };
  if (pool) pool->post(std::move(wrapped));
  else wrapped();
  return true;
}

std::string githubRepoArg(std::string_view host, std::string_view slug) {
  return (!host.empty() && host != "github.com") ? (std::string(host) + "/" + std::string(slug)) : std::string(slug);
}

std::string ghApiPrefix(std::string_view host, bool is_remote, bool graphql = false) {
  std::string cmd = graphql ? "gh api graphql" : "gh api";
  if (!host.empty() && host != "github.com") cmd += " --hostname " + forgeShellSingleQuote(host, is_remote);
  return cmd;
}

std::string extractGithubWorkflowRunId(std::string_view url) {
  constexpr std::string_view kMarker = "/actions/runs/";
  const size_t pos = url.find(kMarker);
  if (pos == std::string_view::npos) return {};
  size_t i = pos + kMarker.size();
  size_t end = i;
  while (end < url.size() && std::isdigit(static_cast<unsigned char>(url[end]))) ++end;
  return end > i ? std::string(url.substr(i, end - i)) : std::string{};
}

void parseGitHubPrSummaryArray(const nlohmann::json& arr,
                               const ParsedRemoteRepo& repo,
                               std::vector<ForgePrSummaryItem>& out) {
  if (!arr.is_array()) return;
  for (const auto& p : arr) {
    if (!p.is_object()) continue;
    ForgePrSummaryItem sm;
    sm.number = llm::jsonIntOr(p, "number", 0);
    sm.host = repo.host;
    sm.repo_slug = repo.slug;
    sm.title = llm::jsonStrOr(p, "title");
    sm.head_branch = llm::jsonStrOr(p, "headRefName");
    sm.state = llm::jsonStrOr(p, "state", "OPEN");
    if (p.contains("author") && p["author"].is_object()) sm.author = llm::jsonStrOr(p["author"], "login");
    sm.url = llm::jsonStrOr(p, "url");
    sm.updated_at = llm::jsonStrOr(p, "updatedAt");
    sm.draft = llm::jsonBoolOr(p, "isDraft", false);
    if (sm.number > 0) out.push_back(std::move(sm));
  }
}

// 单次 GraphQL 查询同步 GitHub PR 的文件已阅状态与评审线程 thread_id / isResolved
void populateGitHubPrGraphqlDetails(agent::IExecutionWorld& world,
                                    const ParsedRemoteRepo& repo,
                                    int pr_number,
                                    std::vector<ForgeChangedFileItem>& files,
                                    std::vector<ForgeReviewCommentItem>& comments,
                                    std::stop_token stop) {
  const size_t slash = repo.slug.find('/');
  if (pr_number <= 0 || (files.empty() && comments.empty()) || slash == std::string::npos || stop.stop_requested()) return;
  const bool remote = world.isRemote();
  const std::string query =
      "query($owner:String!,$name:String!,$num:Int!){repository(owner:$owner,name:$name){"
      "pullRequest(number:$num){files(first:100){nodes{path viewerViewedState}} "
      "reviewThreads(first:100){nodes{id isResolved comments(first:1){nodes{databaseId}}}}}}}";
  std::string cmd = ghApiPrefix(repo.host, remote, true) +
                    " -f " + forgeShellSingleQuote("query=" + query, remote) +
                    " -f " + forgeShellSingleQuote("owner=" + repo.slug.substr(0, slash), remote) +
                    " -f " + forgeShellSingleQuote("name=" + repo.slug.substr(slash + 1), remote) +
                    " -F num=" + std::to_string(pr_number);

  auto res = forgeRunCli(world, std::move(cmd), 10'000, true, stop);
  if (!res || res->exit_code != 0) return;
  auto j = nlohmann::json::parse(res->stdout_text, nullptr, false);
  auto objField = [](const nlohmann::json* cur, const char* k) -> const nlohmann::json* {
    return (cur && cur->is_object() && cur->contains(k) && (*cur)[k].is_object()) ? &(*cur)[k] : nullptr;
  };
  const auto* prj = objField(objField(objField(&j, "data"), "repository"), "pullRequest");
  if (!prj) return;

  if (const auto* fj = objField(prj, "files"); fj && fj->contains("nodes") && (*fj)["nodes"].is_array()) {
    std::unordered_map<std::string, bool> viewed_map;
    for (const auto& n : (*fj)["nodes"]) {
      if (const std::string p = n.is_object() ? llm::jsonStrOr(n, "path") : std::string{}; !p.empty()) {
        viewed_map[p] = (llm::jsonStrOr(n, "viewerViewedState") == "VIEWED");
      }
    }
    for (auto& f : files) {
      if (auto it = viewed_map.find(f.path); it != viewed_map.end()) f.viewed = it->second;
    }
  }

  if (const auto* tj = objField(prj, "reviewThreads"); tj && tj->contains("nodes") && (*tj)["nodes"].is_array()) {
    std::unordered_map<std::string, std::pair<std::string, bool>> thread_map;
    for (const auto& tn : (*tj)["nodes"]) {
      const std::string tid = tn.is_object() ? llm::jsonStrOr(tn, "id") : std::string{};
      const auto* cn = objField(&tn, "comments");
      if (tid.empty() || !cn || !cn->contains("nodes") || !(*cn)["nodes"].is_array() || (*cn)["nodes"].empty()) continue;
      if (const int64_t db_id = llm::jsonInt64Or((*cn)["nodes"][0], "databaseId", 0); db_id > 0) {
        thread_map[std::to_string(db_id)] = {tid, llm::jsonBoolOr(tn, "isResolved", false)};
      }
    }
    std::unordered_set<std::string> assigned_threads;
    for (auto& cm : comments) {
      const std::string& key = !cm.reply_to_id.empty() ? cm.reply_to_id : cm.id;
      if (auto it = thread_map.find(key); it != thread_map.end()) {
        cm.resolved = it->second.second;
        if (assigned_threads.insert(it->second.first).second) cm.thread_id = it->second.first;
      }
    }
  }
}

ForgePrView fetchGitHubSnapshotSync(agent::IExecutionWorld& world,
                                    const ParsedRemoteRepo& repo,
                                    std::string_view current_head,
                                    std::optional<int> explicit_pr_num,
                                    std::stop_token stop) {
  ForgePrView out;
  out.fetched_at_ms = nowEpochMs();
  out.forge_kind = "github";
  out.host = repo.host;
  out.repo_slug = repo.slug;
  if (!current_head.empty()) out.head_branch = std::string(current_head);

  const bool remote_world = world.isRemote();
  const std::string gh_repo = githubRepoArg(repo.host, repo.slug);
  const std::string gh_signin =
      (repo.host != "github.com") ? ("gh auth login --hostname " + repo.host) : std::string{"gh auth login"};

  std::string cmd = "gh pr view ";
  if (explicit_pr_num.has_value()) cmd += std::to_string(*explicit_pr_num) + " ";
  else if (!current_head.empty()) cmd += forgeShellSingleQuote(current_head, remote_world) + " ";
  cmd += "-R " + forgeShellSingleQuote(gh_repo, remote_world) +
         " --json number,title,url,state,isDraft,headRefName,headRefOid,baseRefName,"
         "additions,deletions,mergeStateStatus,reviewDecision,autoMergeRequest,"
         "statusCheckRollup,comments,reviews,files";

  auto fetchOpenPrs = [&]() {
    if (stop.stop_requested()) return;
    auto lr = forgeRunCli(
        world,
        "gh pr list -R " + forgeShellSingleQuote(gh_repo, remote_world) +
            " --state all --limit 25 --json number,title,headRefName,state,isDraft,author,url,updatedAt",
        10'000, true, stop);
    if (lr && lr->exit_code == 0) {
      if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
        parseGitHubPrSummaryArray(arr, repo, out.open_prs);
      }
    }
  };

  auto pr_res = forgeRunCli(world, std::move(cmd), 20'000, true, stop);
  if (!pr_res) {
    out.readiness = ForgePrView::Readiness::Error;
    out.status_message = pr_res.error().message;
    return out;
  }
  if (pr_res->exit_code != 0) {
    const std::string err_l = forgeLowerAscii(pr_res->stderr_text + " " + pr_res->stdout_text);
    if (err_l.find("not recognized") != std::string::npos || err_l.find("command not found") != std::string::npos ||
        (err_l.find("not found") != std::string::npos && err_l.find("gh") != std::string::npos &&
         err_l.find("pull request") == std::string::npos)) {
      out.readiness = ForgePrView::Readiness::CliUnavailable;
      out.sign_in_command = "winget install GitHub.cli";
      out.status_message = "GitHub CLI ('gh') is not installed. Install it and run '" + gh_signin + "'.";
    } else if (err_l.find("auth login") != std::string::npos || err_l.find("not logged into") != std::string::npos ||
               err_l.find("authentication") != std::string::npos) {
      out.readiness = ForgePrView::Readiness::Unauthenticated;
      out.sign_in_command = gh_signin;
      out.status_message = "Run '" + gh_signin + "' to view Pull Request status and checks.";
    } else if (err_l.find("no pull requests found") != std::string::npos) {
      out.readiness = ForgePrView::Readiness::NoChangeRequest;
      out.status_message = "No open Pull Request found for the current branch.";
      fetchOpenPrs();
    } else {
      out.readiness = ForgePrView::Readiness::Error;
      out.status_message = forgeCliErrText(pr_res);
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
    out.auto_merge_enabled = j.contains("autoMergeRequest") && j["autoMergeRequest"].is_object();

    bool any_fail = false;
    bool any_pend = false;
    if (j.contains("statusCheckRollup") && j["statusCheckRollup"].is_array()) {
      for (const auto& ck : j["statusCheckRollup"]) {
        if (!ck.is_object()) continue;
        ForgeCheckItem item;
        item.name = llm::jsonStrOr(ck, "name", llm::jsonStrOr(ck, "context", "check"));
        item.workflow = llm::jsonStrOr(ck, "workflowName");
        item.url = llm::jsonStrOr(ck, "detailsUrl", llm::jsonStrOr(ck, "targetUrl"));
        const std::string concl = llm::jsonStrOr(ck, "conclusion", llm::jsonStrOr(ck, "state"));
        item.state = !concl.empty() ? forgeNormalizeCheckState(concl) : forgeNormalizeCheckState(llm::jsonStrOr(ck, "status"));
        if (item.state == "failure") any_fail = true;
        else if (item.state == "pending") any_pend = true;
        out.checks.push_back(std::move(item));
      }
    }
    out.checks_rollup = out.checks.empty() ? "none" : (any_fail ? "failure" : (any_pend ? "pending" : "success"));

    auto appendComments = [&](const char* key) {
      if (!j.contains(key) || !j[key].is_array()) return;
      for (const auto& cj : j[key]) {
        if (!cj.is_object()) continue;
        const std::string body = forgeTrimAscii(llm::jsonStrOr(cj, "body"));
        if (body.empty()) continue;
        ForgeReviewCommentItem cm;
        cm.id = llm::jsonStrOr(cj, "id");
        if (cj.contains("author") && cj["author"].is_object()) cm.author = llm::jsonStrOr(cj["author"], "login", "reviewer");
        cm.path = llm::jsonStrOr(cj, "path");
        cm.line = llm::jsonIntOr(cj, "line", 0);
        cm.body = body;
        cm.created_at = llm::jsonStrOr(cj, "createdAt", llm::jsonStrOr(cj, "submittedAt"));
        out.comments.push_back(std::move(cm));
      }
    };
    appendComments("reviews");
    appendComments("comments");

    // 拉取 PR 行级代码评审评论（带数字 ID 与根线程 ID，支持 Diff 行内定位与线程回复）
    if (out.number > 0 && !repo.slug.empty() && !stop.stop_requested()) {
      std::string ccmd = ghApiPrefix(repo.host, remote_world) + " " +
                         forgeShellSingleQuote("repos/" + repo.slug + "/pulls/" + std::to_string(out.number) +
                                                   "/comments?per_page=100",
                                               remote_world);
      if (auto cr = forgeRunCli(world, std::move(ccmd), 10'000, true, stop); cr && cr->exit_code == 0) {
        if (auto arr = nlohmann::json::parse(cr->stdout_text, nullptr, false); arr.is_array()) {
          for (const auto& cj : arr) {
            const std::string body = cj.is_object() ? forgeTrimAscii(llm::jsonStrOr(cj, "body")) : std::string{};
            if (body.empty()) continue;
            ForgeReviewCommentItem cm;
            if (const int64_t id_n = llm::jsonInt64Or(cj, "id", 0); id_n > 0) cm.id = std::to_string(id_n);
            const int64_t root_n = llm::jsonInt64Or(cj, "in_reply_to_id", 0);
            cm.reply_to_id = (root_n > 0) ? std::to_string(root_n) : cm.id;
            if (cj.contains("user") && cj["user"].is_object()) cm.author = llm::jsonStrOr(cj["user"], "login", "reviewer");
            cm.path = llm::jsonStrOr(cj, "path");
            cm.line = llm::jsonIntOr(cj, "line", llm::jsonIntOr(cj, "original_line", 0));
            cm.body = body;
            cm.created_at = llm::jsonStrOr(cj, "created_at");
            out.comments.push_back(std::move(cm));
          }
        }
      }
    }

    if (j.contains("files") && j["files"].is_array()) {
      for (const auto& f : j["files"]) {
        const std::string p = f.is_object() ? llm::jsonStrOr(f, "path") : std::string{};
        if (!p.empty()) out.changed_files.push_back({p, llm::jsonIntOr(f, "additions", 0), llm::jsonIntOr(f, "deletions", 0)});
      }
    }
    populateGitHubPrGraphqlDetails(world, repo, out.number, out.changed_files, out.comments, stop);
    fetchOpenPrs();
    return out;
  } catch (const std::exception& e) {
    out.readiness = ForgePrView::Readiness::Error;
    out.status_message = std::string("Failed parsing 'gh pr view' JSON: ") + e.what();
    return out;
  }
}

ForgePrView fetchForgeSnapshotSync(agent::IExecutionWorld& world,
                                   const std::vector<std::string>& admitted_glab_hosts,
                                   const ForgeHostRoutingConfig& routing,
                                   std::stop_token stop,
                                   std::optional<ParsedChangeRequestUrl> explicit_url = std::nullopt) {
  std::optional<ParsedRemoteRepo> repo;
  std::string current_head;
  if (explicit_url.has_value()) {
    repo = ParsedRemoteRepo{explicit_url->forge_kind, explicit_url->host, explicit_url->slug};
  } else {
    std::string err;
    repo = forgeDetectWorkspaceRemote(world, admitted_glab_hosts, routing, stop, &err);
    if (!repo) {
      ForgePrView out;
      out.fetched_at_ms = nowEpochMs();
      out.readiness = ForgePrView::Readiness::NotGitRepo;
      out.status_message = std::move(err);
      return out;
    }
    if (auto hr = forgeRunCli(world, forgeGitSafePrefix(world.isRemote()) + "rev-parse --abbrev-ref HEAD", 3'000, false,
                              stop);
        hr && hr->exit_code == 0) {
      const std::string br = forgeTrimAscii(hr->stdout_text);
      if (!br.empty() && br != "HEAD") current_head = br;
    }
  }
  const std::optional<int> explicit_num =
      explicit_url.has_value() ? std::optional<int>(explicit_url->number) : std::nullopt;
  return (repo->forge_kind == "gitlab")
             ? fetchGitLabSnapshotSync(world, *repo, current_head, explicit_num, stop)
             : fetchGitHubSnapshotSync(world, *repo, current_head, explicit_num, stop);
}

ForgePrListResult fetchForgePrListSync(agent::IExecutionWorld& world,
                                       const std::vector<std::string>& admitted_glab_hosts,
                                       const ForgeHostRoutingConfig& routing,
                                       const ForgePrListFilter& filter,
                                       std::stop_token stop,
                                       std::optional<ParsedRemoteRepo> explicit_repo = std::nullopt) {
  ForgePrListResult out;
  out.fetched_at_ms = nowEpochMs();
  std::optional<ParsedRemoteRepo> repo = std::move(explicit_repo);
  if (!repo) {
    repo = forgeDetectWorkspaceRemote(world, admitted_glab_hosts, routing, stop, &out.error);
    if (!repo) return out;
  }

  if (repo->forge_kind == "gitlab") {
    out = fetchGitLabMrListSync(world, *repo, filter, stop);
  } else {
    const bool remote_world = world.isRemote();
    const std::string st = forgeUpperAscii(forgeTrimAscii(filter.state));
    std::string author = forgeTrimAscii(filter.author);
    if (!author.empty() && author.front() == '@') author.erase(author.begin());
    const std::string gh_state =
        (st == "MERGED") ? "merged" : (st == "CLOSED" ? "closed" : (st == "ALL" ? "all" : "open"));
    std::string cmd = "gh pr list -R " + forgeShellSingleQuote(githubRepoArg(repo->host, repo->slug), remote_world) +
                      " --state " + gh_state + " --limit 30";
    if (!author.empty()) cmd += " --author " + forgeShellSingleQuote(author, remote_world);
    cmd += " --json number,title,headRefName,state,isDraft,author,url,updatedAt";
    auto lr = forgeRunCli(world, std::move(cmd), 12'000, true, stop);
    if (!lr || lr->exit_code != 0) {
      out.error = forgeCliErrText(lr);
      return out;
    }
    if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
      parseGitHubPrSummaryArray(arr, *repo, out.items);
    }
  }

  const bool sort_oldest = (forgeLowerAscii(forgeTrimAscii(filter.sort)) == "oldest");
  std::sort(out.items.begin(), out.items.end(), [&](const ForgePrSummaryItem& a, const ForgePrSummaryItem& b) {
    if (sort_oldest) return a.number < b.number;
    if (!a.updated_at.empty() && !b.updated_at.empty() && a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
    return a.number > b.number;
  });
  return out;
}

std::string fetchGitHubPrDiffSync(agent::IExecutionWorld& world,
                                  const ForgePrView& prior,
                                  std::stop_token stop,
                                  std::string* err_out) {
  std::string cmd = "gh pr diff";
  if (prior.number > 0) cmd += " " + std::to_string(prior.number);
  if (!prior.repo_slug.empty()) {
    cmd += " -R " + forgeShellSingleQuote(githubRepoArg(prior.host, prior.repo_slug), world.isRemote());
  }
  auto res = forgeRunCli(world, std::move(cmd), 25'000, true, stop, kForgeMaxDiffBytes + 4096u);
  if (!res || res->exit_code != 0) {
    if (err_out) *err_out = forgeCliErrText(res);
    return {};
  }
  std::string diff = std::move(res->stdout_text);
  if (diff.size() > kForgeMaxDiffBytes) {
    diff = utf::capUtf8Prefix(diff, kForgeMaxDiffBytes);
    if (const size_t nl = diff.rfind('\n'); nl != std::string::npos && nl + 1 < diff.size()) diff.resize(nl + 1);
    diff += "\n... [diff truncated at 512 KiB]\n";
  }
  return diff;
}

// 同步 GitHub 远端文件 Viewed 状态（GraphQL markFileAsViewed / unmarkFileAsViewed）
std::string syncGitHubFileViewedSync(agent::IExecutionWorld& world,
                                     const ForgePrView& prior,
                                     std::string_view file_path,
                                     bool viewed,
                                     std::stop_token stop) {
  if (prior.number <= 0 || file_path.empty()) return "Missing PR number or file path.";
  const bool remote = world.isRemote();
  std::string id_cmd = "gh pr view " + std::to_string(prior.number);
  if (!prior.repo_slug.empty()) id_cmd += " -R " + forgeShellSingleQuote(githubRepoArg(prior.host, prior.repo_slug), remote);
  auto id_res = forgeRunCli(world, id_cmd + " --json id", 12'000, true, stop);
  if (!id_res || id_res->exit_code != 0) return forgeCliErrText(id_res);
  auto id_j = nlohmann::json::parse(id_res->stdout_text, nullptr, false);
  const std::string pr_id = id_j.is_object() ? llm::jsonStrOr(id_j, "id") : std::string{};
  if (pr_id.empty()) return "Failed to resolve GitHub PR GraphQL node ID.";

  const std::string mut =
      viewed ? "mutation($prId:ID!,$path:String!){markFileAsViewed(input:{pullRequestId:$prId,path:$path}){clientMutationId}}"
             : "mutation($prId:ID!,$path:String!){unmarkFileAsViewed(input:{pullRequestId:$prId,path:$path}){clientMutationId}}";
  std::string cmd = ghApiPrefix(prior.host, remote, true) +
                    " -f " + forgeShellSingleQuote("query=" + mut, remote) +
                    " -f " + forgeShellSingleQuote("prId=" + pr_id, remote) +
                    " -f " + forgeShellSingleQuote("path=" + std::string(file_path), remote);
  auto r = forgeRunCli(world, std::move(cmd), 15'000, true, stop);
  return (!r || r->exit_code != 0) ? forgeCliErrText(r) : std::string{};
}

std::string runForgeWriteActionSync(agent::IExecutionWorld& world,
                                    const ForgePrView& prior,
                                    const std::vector<std::string>& admitted_glab_hosts,
                                    const ForgeHostRoutingConfig& routing,
                                    std::string_view action,
                                    std::string_view param,
                                    std::stop_token stop) {
  std::string kind = prior.forge_kind;
  if (kind.empty()) {
    if (auto parsed = forgeDetectWorkspaceRemote(world, admitted_glab_hosts, routing, stop)) kind = parsed->forge_kind;
  }
  if (kind.empty()) return "Unable to detect GitHub/GitLab remote for workspace.";
  if (kind == "gitlab") return runGitLabWriteActionSync(world, prior, action, param, stop);

  const bool remote_world = world.isRemote();
  const std::string num_arg = prior.number > 0 ? (" " + std::to_string(prior.number)) : std::string{};
  const std::string repo_flag = prior.repo_slug.empty()
      ? std::string{} : (" -R " + forgeShellSingleQuote(githubRepoArg(prior.host, prior.repo_slug), remote_world));
  auto run = [&](std::string cmd) -> std::string {
    auto r = forgeRunCli(world, std::move(cmd), 30'000, true, stop);
    return (!r || r->exit_code != 0) ? forgeCliErrText(r) : std::string{};
  };

  if (action == "merge") {
    const std::string m = param.empty() ? "merge" : forgeLowerAscii(param);
    const std::string flag = (m == "squash") ? "--squash" : (m == "rebase" ? "--rebase" : "--merge");
    std::string cmd = "gh pr merge" + num_arg + repo_flag + " " + flag;
    if (forgeIsHexCommitSha(prior.head_sha)) cmd += " --match-head-commit " + prior.head_sha;
    return run(std::move(cmd));
  }
  if (action == "ready") return run("gh pr ready" + num_arg + repo_flag);
  if (action == "close") return run("gh pr close" + num_arg + repo_flag);
  if (action == "reopen") return run("gh pr reopen" + num_arg + repo_flag);
  if (action == "auto_merge") {
    const std::string p = forgeLowerAscii(param);
    if (p == "off") return run("gh pr merge" + num_arg + repo_flag + " --disable-auto");
    std::string method = "merge";
    if (const size_t bar = p.find('|'); bar != std::string::npos) {
      const std::string m = p.substr(bar + 1);
      if (m == "squash" || m == "rebase") method = m;
    }
    const std::string flag = method == "squash" ? " --squash" : (method == "rebase" ? " --rebase" : " --merge");
    return run("gh pr merge" + num_arg + repo_flag + " --auto" + flag);
  }
  if (action == "rerun") {
    std::vector<std::string> run_ids;
    for (const auto& ck : prior.checks) {
      if (ck.state != "failure") continue;
      std::string rid = extractGithubWorkflowRunId(ck.url);
      if (!rid.empty() && std::find(run_ids.begin(), run_ids.end(), rid) == run_ids.end()) run_ids.push_back(std::move(rid));
    }
    if (run_ids.empty()) {
      std::string lcmd = "gh run list" + repo_flag + " --status failure --json databaseId --limit 5";
      if (!prior.head_branch.empty()) lcmd += " --branch " + forgeShellSingleQuote(prior.head_branch, remote_world);
      if (auto lr = forgeRunCli(world, std::move(lcmd), 15'000, true, stop); lr && lr->exit_code == 0) {
        if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
          for (const auto& item : arr) {
            if (const int64_t id_num = llm::jsonInt64Or(item, "databaseId", 0); id_num > 0) run_ids.push_back(std::to_string(id_num));
          }
        }
      }
    }
    if (run_ids.empty()) return run("gh run rerun" + repo_flag + " --failed");
    std::string first_err;
    for (const auto& rid : run_ids) {
      if (std::string e = run("gh run rerun " + rid + repo_flag + " --failed"); !e.empty() && first_err.empty()) first_err = std::move(e);
    }
    return first_err;
  }
  if (action == "review") {
    const size_t bar = param.find('|');
    const std::string kind_s = (bar == std::string_view::npos) ? std::string(param) : std::string(param.substr(0, bar));
    const std::string body = (bar == std::string_view::npos) ? std::string{} : std::string(param.substr(bar + 1));
    const std::string flag =
        (kind_s == "approve") ? "--approve" : (kind_s == "request-changes" ? "--request-changes" : "--comment");
    std::string cmd = "gh pr review" + num_arg + repo_flag + " " + flag;
    if (!body.empty()) cmd += " --body " + forgeShellSingleQuote(body, remote_world);
    return run(std::move(cmd));
  }
  // GitHub PR 行级评审评论：POST repos/{owner}/{repo}/pulls/{num}/comments
  if (action == "line_comment") {
    if (prior.number <= 0 || prior.repo_slug.empty()) return "Missing Pull Request number or repository slug.";
    if (!forgeIsHexCommitSha(prior.head_sha)) return "Missing Pull Request HEAD commit SHA.";
    auto j = nlohmann::json::parse(param, nullptr, false);
    const std::string path = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "path")) : std::string{};
    const int line = j.is_object() ? llm::jsonIntOr(j, "line", 0) : 0;
    const std::string body = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "body")) : std::string{};
    if (path.empty() || line <= 0 || body.empty()) return "Invalid line comment parameters.";
    return run(ghApiPrefix(prior.host, remote_world) + " -X POST " +
               forgeShellSingleQuote("repos/" + prior.repo_slug + "/pulls/" + std::to_string(prior.number) + "/comments",
                                     remote_world) +
               " -f " + forgeShellSingleQuote("body=" + body, remote_world) +
               " -f " + forgeShellSingleQuote("commit_id=" + prior.head_sha, remote_world) +
               " -f " + forgeShellSingleQuote("path=" + path, remote_world) +
               " -F line=" + std::to_string(line) + " -f side=RIGHT");
  }
  // GitHub PR 行级评审评论回复：POST repos/{owner}/{repo}/pulls/{num}/comments/{id}/replies
  if (action == "reply_comment") {
    if (prior.number <= 0 || prior.repo_slug.empty()) return "Missing Pull Request number or repository slug.";
    auto j = nlohmann::json::parse(param, nullptr, false);
    const std::string cid = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "comment_id")) : std::string{};
    const std::string body = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "body")) : std::string{};
    const bool valid_cid = !cid.empty() && std::all_of(cid.begin(), cid.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    if (!valid_cid || body.empty()) return "GitHub review thread reply requires a numeric review comment ID and non-empty body.";
    const std::string ep = "repos/" + prior.repo_slug + "/pulls/" + std::to_string(prior.number) + "/comments/" + cid + "/replies";
    return run(ghApiPrefix(prior.host, remote_world) + " -X POST " + forgeShellSingleQuote(ep, remote_world) +
               " -f " + forgeShellSingleQuote("body=" + body, remote_world));
  }
  // GitHub PR 评审线程解决/取消解决：GraphQL resolveReviewThread / unresolveReviewThread
  if (action == "resolve_thread") {
    auto j = nlohmann::json::parse(param, nullptr, false);
    const std::string tid = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "thread_id")) : std::string{};
    const bool want_resolved = j.is_object() && llm::jsonBoolOr(j, "resolved", true);
    if (tid.empty()) return "Missing GitHub review thread ID.";
    const std::string mut = want_resolved
        ? "mutation($id:ID!){resolveReviewThread(input:{threadId:$id}){thread{id isResolved}}}"
        : "mutation($id:ID!){unresolveReviewThread(input:{threadId:$id}){thread{id isResolved}}}";
    return run(ghApiPrefix(prior.host, remote_world, true) +
               " -f " + forgeShellSingleQuote("query=" + mut, remote_world) +
               " -f " + forgeShellSingleQuote("id=" + tid, remote_world));
  }
  if (action == "checkout") {
    std::string pr_num;
    if (!forgeParseStrictPositiveInt(param, pr_num)) return "Invalid Pull Request number for checkout.";
    return run("gh pr checkout " + pr_num + repo_flag);
  }
  return "Unsupported forge action: " + std::string(action);
}

class ForgeBuiltinPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    if (auto wt = worktree_svc_.lock()) wt->setRetainOnArchive(llm::jsonBoolOr(new_cfg, "retain_on_archive", false));
    if (routing_state_) {
      std::scoped_lock lk(routing_state_->mu);
      routing_state_->cfg = forgeReadHostRoutingConfig(new_cfg);
    }
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    worktree_svc_ = ctx.service<WorktreeService>();
    routing_state_ = std::make_shared<RoutingState>();
    onConfigChanged(ctx.config());

    auto svc = std::make_shared<ForgeService>();
    auto coord = std::make_shared<ForgeAsyncCoord>();
    auto routing_state = routing_state_;
    auto* pool = ctx.threadPool();
    auto worlds = ctx.worldRegistryPtr();
    auto smgr = ctx.sessionManagerPtr();
    std::weak_ptr<ForgeService> weak_svc = svc;

    // 发现有效 PR/MR 且会话活跃时，按 (session_id, url) 去重落盘 plugin:forge-session/binding
    auto persistBinding = [coord, smgr](const std::string& sid, const std::string& ws, const ForgePrView& view) {
      if (sid.empty() || !smgr || view.readiness != ForgePrView::Readiness::Ready || view.number <= 0 || view.url.empty()) return;
      const std::string dedup = sid + "|" + view.url;
      {
        std::scoped_lock lk(coord->mu);
        if (coord->persisted_bindings.contains(dedup)) return;
      }
      if (auto live = smgr->findLiveSession(sid)) {
        const char* act = ws.starts_with("url:") ? "track" : "discover";
        if (live->appendPluginEvent("forge-session", "binding", {{"action", act}, {"url", view.url}})) {
          std::scoped_lock lk(coord->mu);
          coord->persisted_bindings.insert(dedup);
        }
      }
    };

    static constexpr const char* kResolveWorldErr = "Cannot resolve execution world for workspace.";
    auto snapshotRouting = [routing_state]() -> ForgeHostRoutingConfig {
      std::scoped_lock lk(routing_state->mu);
      return routing_state->cfg;
    };
    // 关联工作区键与会话 ID，使 url: 标签页动作也能正确解析 SSH/Worktree 世界
    auto rememberSession = [coord](const std::string& ws, const std::string& sid) {
      if (ws.empty() || sid.empty()) return;
      std::scoped_lock lk(coord->mu);
      coord->ws_session_ids[ws] = sid;
      if (!ws.starts_with("url:")) coord->session_workspaces[sid] = ws;
    };
    auto resolveWorldFor = [coord, worlds](const std::string& sid, const std::string& ws) {
      std::string eff_sid = sid;
      std::string ws_path = ws;
      bool url_key = ws.starts_with("url:");
      {
        std::scoped_lock lk(coord->mu);
        if (url_key) {
          if (eff_sid.empty()) {
            if (auto it = coord->ws_session_ids.find(ws); it != coord->ws_session_ids.end()) eff_sid = it->second;
          }
          // URL 标签页无需仓库 cwd，但世界仍应根植于会话工作区，避免沙箱对进程当前目录做 ACL 失败
          if (!eff_sid.empty()) {
            if (auto it = coord->session_workspaces.find(eff_sid); it != coord->session_workspaces.end()) ws_path = it->second;
          }
        }
      }
      return worlds->resolve(eff_sid, url_key ? ws_path : ws);
    };
    auto resolveRefresh = [](agent::IExecutionWorld& w, const std::string& ws_key,
                             const std::vector<std::string>& hosts, const ForgeHostRoutingConfig& routing,
                             std::stop_token tok) -> ForgePrView {
      return ws_key.starts_with("url:")
                 ? fetchForgeSnapshotSync(w, hosts, routing, tok, parseChangeRequestUrl(std::string_view(ws_key).substr(4)))
                 : fetchForgeSnapshotSync(w, hosts, routing, tok);
    };

    auto publishErr = [](const std::shared_ptr<ForgeService>& t, const std::string& ws, std::string msg, bool keep_prior) {
      ForgePrView v = keep_prior ? t->snapshotForWorkspace(ws) : ForgePrView{};
      v.readiness = ForgePrView::Readiness::Error;
      v.action_busy = false;
      v.status_message = std::move(msg);
      t->publishSnapshot(ws, std::move(v));
    };

    svc->bindRefreshImpl([weak_svc, coord, pool, worlds, snapshotRouting, rememberSession, resolveWorldFor,
                          resolveRefresh, persistBinding, publishErr](std::string sid, std::string ws) {
      auto live = weak_svc.lock();
      if (!worlds || ws.empty() || !live) return;
      rememberSession(ws, sid);
      const auto stop_tok = coord->stop_src.get_token();
      postForgeTask(
          coord, pool, ws,
          [&]() {
            ForgePrView loading = live->snapshotForWorkspace(ws);
            loading.readiness = ForgePrView::Readiness::Loading;
            live->publishSnapshot(ws, std::move(loading));
          },
          [weak_svc, resolveWorldFor, stop_tok, snapshotRouting, resolveRefresh, persistBinding, publishErr, sid, ws]() {
            if (stop_tok.stop_requested()) return;
            auto target = weak_svc.lock();
            if (!target) return;
            std::vector<std::string> hosts = target->admittedGlabHosts();
            if (hosts.empty()) {
              hosts = mergeAdmittedGlabHosts(hosts, probeGlabSignedInHosts(stop_tok));
              if (!hosts.empty()) target->setAdmittedGlabHosts(hosts);
            }
            const auto routing = snapshotRouting();
            if (ws.starts_with("url:") && !parseChangeRequestUrl(std::string_view(ws).substr(4))) {
              publishErr(target, ws, "Unsupported PR / MR URL format: " + ws.substr(4), false);
              return;
            }
            auto world = resolveWorldFor(sid, ws);
            if (!world) { publishErr(target, ws, kResolveWorldErr, true); return; }
            auto fetched = resolveRefresh(*world, ws, hosts, routing, stop_tok);
            if (!stop_tok.stop_requested()) {
              persistBinding(sid, ws, fetched);
              target->publishSnapshot(ws, std::move(fetched));
            }
          });
    });

    svc->bindListImpl([weak_svc, coord, pool, worlds, snapshotRouting, rememberSession, resolveWorldFor](
                          std::string sid, std::string ws, ForgePrListFilter filter) {
      auto live = weak_svc.lock();
      if (!worlds || ws.empty() || !live) return;
      rememberSession(ws, sid);
      const auto stop_tok = coord->stop_src.get_token();
      postForgeTask(
          coord, pool, "list:" + ws + ":" + filter.cacheKey(),
          [&]() {
            ForgePrListResult loading = live->prListSnapshot(ws, filter);
            loading.loading = true;
            live->publishPrList(ws, filter, std::move(loading));
          },
          [weak_svc, resolveWorldFor, stop_tok, snapshotRouting, sid, ws, filter]() {
            if (stop_tok.stop_requested()) return;
            auto target = weak_svc.lock();
            if (!target) return;
            std::optional<ParsedRemoteRepo> explicit_repo;
            if (ws.starts_with("url:")) {
              if (auto p = parseChangeRequestUrl(std::string_view(ws).substr(4))) explicit_repo = ParsedRemoteRepo{p->forge_kind, p->host, p->slug};
            }
            auto world = resolveWorldFor(sid, ws);
            if (!world) {
              ForgePrListResult err_res = target->prListSnapshot(ws, filter);
              err_res.loading = false;
              err_res.error = kResolveWorldErr;
              target->publishPrList(ws, filter, std::move(err_res));
              return;
            }
            auto res = fetchForgePrListSync(*world, target->admittedGlabHosts(), snapshotRouting(), filter, stop_tok, std::move(explicit_repo));
            if (!stop_tok.stop_requested()) target->publishPrList(ws, filter, std::move(res));
          });
    });

    svc->bindHostProbeImpl([weak_svc, coord, pool](std::string platform, std::string host) {
      const auto stop_tok = coord->stop_src.get_token();
      postForgeTask(coord, pool, {}, []() {}, [weak_svc, stop_tok, plat = std::move(platform), h = std::move(host)]() {
        if (stop_tok.stop_requested()) return;
        auto res = probeForgeHostAuthSync(plat, h, stop_tok);
        if (!stop_tok.stop_requested()) { if (auto t = weak_svc.lock()) t->publishHostProbe(std::move(res)); }
      });
    });

    svc->bindActionImpl([weak_svc, coord, pool, worlds, snapshotRouting, resolveWorldFor, resolveRefresh](
                            std::string ws, std::string action, std::string param, std::string* err) -> bool {
      auto live = weak_svc.lock();
      if (ws.empty() || !worlds || !live) {
        if (err) *err = ws.empty() ? "Workspace path is empty." : "Forge service is unavailable.";
        return false;
      }
      const auto stop_tok = coord->stop_src.get_token();
      ForgePrView cur = live->snapshotForWorkspace(ws);

      // 异步拉取远程 Unified Diff：独立发布结果，不影响写操作忙态
      if (action == "fetch_diff") {
        return postForgeTask(coord, pool, {}, []() {}, [weak_svc, resolveWorldFor, stop_tok, cur, ws]() {
          if (stop_tok.stop_requested()) return;
          auto target = weak_svc.lock();
          if (!target) return;
          auto world = resolveWorldFor({}, ws);
          if (!world) { target->publishPrDiff(ws, {}, kResolveWorldErr); return; }
          std::string derr;
          std::string diff = (cur.forge_kind == "gitlab") ? fetchGitLabMrDiffSync(*world, cur, stop_tok, &derr)
                                                          : fetchGitHubPrDiffSync(*world, cur, stop_tok, &derr);
          if (!stop_tok.stop_requested()) target->publishPrDiff(ws, std::move(diff), std::move(derr));
        });
      }

      // 远端同步文件 Viewed 标记：失败时记录日志并单次持锁原子回滚乐观状态
      if (action == "set_viewed") {
        const size_t nl = param.rfind('\n');
        const std::string file_path = (nl == std::string::npos) ? param : param.substr(0, nl);
        const bool want_viewed = (nl != std::string::npos && param.substr(nl + 1) == "1");
        return postForgeTask(coord, pool, {}, []() {}, [weak_svc, resolveWorldFor, stop_tok, cur, ws, file_path, want_viewed]() {
          if (stop_tok.stop_requested() || cur.forge_kind == "gitlab") return;
          auto world = resolveWorldFor({}, ws);
          const std::string serr = world ? syncGitHubFileViewedSync(*world, cur, file_path, want_viewed, stop_tok) : kResolveWorldErr;
          if (!serr.empty() && !stop_tok.stop_requested()) {
            DSH_LOG_WARN("forge", "Remote viewed sync failed for " + file_path + ": " + serr);
            if (auto target = weak_svc.lock()) target->revertFileViewed(ws, cur.number, cur.head_sha, file_path, want_viewed, serr);
          }
        });
      }

      std::string sync_err;
      const bool ok = postForgeTask(
          coord, pool, {},
          [&]() {
            cur.action_busy = true;
            cur.last_action_error.clear();
            live->publishSnapshot(ws, cur);
          },
          [weak_svc, resolveWorldFor, stop_tok, cur, resolveRefresh, snapshotRouting,
           ws, act = std::move(action), prm = std::move(param),
           sync_err_ptr = pool ? nullptr : &sync_err]() {
            if (stop_tok.stop_requested()) return;
            auto world = resolveWorldFor({}, ws);
            if (!world) {
              if (sync_err_ptr) *sync_err_ptr = kResolveWorldErr;
              if (auto target = weak_svc.lock()) {
                ForgePrView snap = target->snapshotForWorkspace(ws);
                snap.action_busy = false;
                snap.last_action_error = kResolveWorldErr;
                target->publishSnapshot(ws, std::move(snap));
              }
              return;
            }
            auto target = weak_svc.lock();
            const auto hosts = target ? target->admittedGlabHosts() : std::vector<std::string>{};
            const auto routing = snapshotRouting();
            const std::string act_err = runForgeWriteActionSync(*world, cur, hosts, routing, act, prm, stop_tok);
            if (stop_tok.stop_requested()) return;
            auto refreshed = resolveRefresh(*world, ws, hosts, routing, stop_tok);
            refreshed.action_busy = false;
            refreshed.last_action_error = act_err;
            if (sync_err_ptr) *sync_err_ptr = act_err;
            if (auto t = weak_svc.lock()) t->publishSnapshot(ws, std::move(refreshed));
          });
      if (!ok) { if (err) *err = "Forge plugin is shutting down."; return false; }
      if (!pool && !sync_err.empty()) { if (err) *err = sync_err; return false; }
      return true;
    });

    ctx.defer([svc, coord]() {
      svc->bindRefreshImpl(nullptr);
      svc->bindListImpl(nullptr);
      svc->bindActionImpl(nullptr);
      svc->bindHostProbeImpl(nullptr);
      {
        std::scoped_lock lk(coord->mu);
        coord->stopped = true;
      }
      coord->stop_src.request_stop();
      std::unique_lock lk(coord->mu);
      coord->cv.wait(lk, [&]() { return coord->active_tasks == 0; });
    });

    ctx.provideService<ForgeService>(svc);

    ctx.intercept<agent::ToolPostExecuteContext>(
        [svc](agent::ToolPostExecuteContext& post, const std::function<void()>& next) {
          next();
          if ((post.tool_name == "bash" || post.tool_name == "pwsh") &&
              !post.result.is_error && post.parsed_args.is_object()) {
            const std::string cmd = llm::jsonStrOr(post.parsed_args, "command");
            if (cmd.find("git push") != std::string::npos || cmd.find("gh pr") != std::string::npos ||
                cmd.find("glab mr") != std::string::npos) {
              svc->requestRefresh(post.session.session_id, post.session.workspace_uri);
            }
          }
        });

    // 订阅 turn/end 会话事件：绑定 PR 或位于 Git 工作区时按 10 秒最小节流间隔触发异步刷新
    ctx.on<agent::SessionEventNotice>([svc, coord](const agent::SessionEventNotice& notice) {
      if (notice.event.type != "turn/end") return;
      const std::string& ws = notice.session.workspace_uri;
      if (ws.empty()) return;
      const ForgePrView snap = svc->snapshotForWorkspace(ws);
      const bool bound_pr = (snap.readiness == ForgePrView::Readiness::Ready && snap.number > 0);
      if (!bound_pr && (snap.readiness == ForgePrView::Readiness::NotGitRepo || !isLikelyGitWorkspace(ws))) return;
      constexpr int64_t kTurnEndThrottleMs = 10'000;
      const int64_t now_ms = nowEpochMs();
      {
        std::scoped_lock lk(coord->mu);
        if (coord->stopped) return;
        auto& last = coord->last_turn_refresh_ms[ws];
        if (last > 0 && (now_ms - last) < kTurnEndThrottleMs) return;
        last = now_ms;
      }
      svc->requestRefresh(notice.session.session_id, ws);
    });

    ctx.on<agent::SessionDisposedNotice>([coord](const agent::SessionDisposedNotice& notice) {
      if (notice.session_id.empty()) return;
      const std::string prefix = notice.session_id + "|";
      std::scoped_lock lk(coord->mu);
      std::erase_if(coord->persisted_bindings, [&](const std::string& k) { return k.starts_with(prefix); });
      std::erase_if(coord->ws_session_ids, [&](const auto& kv) { return kv.second == notice.session_id; });
      coord->session_workspaces.erase(notice.session_id);
    });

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
  struct RoutingState {
    std::mutex mu;
    ForgeHostRoutingConfig cfg;
  };

  std::weak_ptr<WorktreeService> worktree_svc_;
  std::shared_ptr<RoutingState> routing_state_;
};

constexpr const char* kForgeDetailZh = R"MD(## 功能说明

集中提供 **代码变更请求（GitHub PR / GitLab MR）** 侧栏跟踪与 **隔离 Git 工作树（Worktree）** 任务管理：

- **GitHub PR 与 GitLab MR 协同**：自动关联当前分支的变更请求，实时展示草稿/可合并状态、CI 流水线检查、代码评审讨论串与远程 Unified Diff，并支持 Merge/Squash/Rebase 合并、关闭/重开、自动合并及重跑失败检查。
- **独立工作树隔离**：提供 `enter_worktree` 与 `exit_worktree` 工具，在仓库 `.agents/worktrees/<branch>` 下创建独立分支检出并写入 `.git/info/exclude`。
- **归档自动回收**：归档会话时默认自动清理其创建的干净未引用工作树（可在配置中保留）。

> GitHub 功能需在本机安装 `gh` 并执行 `gh auth login`；GitLab 功能需在本机安装 `glab` 并执行 `glab auth login`。
)MD";

constexpr const char* kForgeDetailEn = R"MD(## Overview

Combines **GitHub PR / GitLab MR change request tracking** with **isolated Git worktrees**:

- **GitHub PRs & GitLab MRs**: Follow CI check runs, pipelines, mergeability, remote unified diffs, and review discussions beside your conversation, or merge (Merge/Squash/Rebase), close/reopen, toggle auto-merge, and rerun failed checks.
- **Isolated Git worktrees**: Provides `enter_worktree` and `exit_worktree` tools backed by `<repo>/.agents/worktrees/<branch>` (excluded via `.git/info/exclude`).
- **Archive cleanup**: Clean, unreferenced worktrees created by a session are reclaimed on archive unless retention is enabled.

> GitHub features require `gh` (`gh auth login`). GitLab features require `glab` (`glab auth login`).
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
      {"retain_on_archive", "归档会话时保留工作树", "Keep worktrees when archiving sessions",
       "开启后归档会话时不自动清理其创建的干净工作树检出目录",
       "Keep clean worktree checkouts created by a session when archiving it", ConfigFieldKind::Bool, false, 0, 0, {}},
      {"github_hosts", "GitHub 自建主机列表", "GitHub Enterprise hosts",
       "自定义 GitHub Enterprise 域名列表（如 github.company.com），用于识别企业仓远端",
       "Custom GitHub Enterprise hostnames (e.g. github.company.com) for remote routing",
       ConfigFieldKind::StringList, nlohmann::json::array(), 0, 0, {}},
      {"gitlab_hosts", "GitLab 自建主机列表", "Self-hosted GitLab hosts",
       "自定义 GitLab 域名列表（如 git.company.com），命中时优先按 GitLab 处理",
       "Custom GitLab hostnames (e.g. git.company.com) routed to GitLab with top priority",
       ConfigFieldKind::StringList, nlohmann::json::array(), 0, 0, {}},
  };
  m.declared_components = {
      {"tool", "enter_worktree", "Create or enter an isolated Git worktree for the current session", true, true,
       "为当前会话创建或进入隔离的 Git 工作树"},
      {"tool", "exit_worktree", "Leave the active Git worktree and return to the source checkout", true, true,
       "退出当前 Git 工作树并回到源仓库目录"},
      {"command", "/pr", "Inspect current branch PR/MR checks and review comments", true, true,
       "检查当前分支 PR/MR 的 CI 检查与评审意见"},
      {"service", "forge-github", "GitHub Pull Request checks, review threads, and merge actions via gh CLI", true, false,
       "通过 gh CLI 提供 GitHub PR 检查、评审讨论与合并操作", true},
      {"service", "forge-gitlab", "GitLab Merge Request pipelines, discussions, and merge actions via glab CLI", true, false,
       "通过 glab CLI 提供 GitLab MR 流水线、讨论与合并操作", true},
      {"service", "forge-pr-panel", "Change requests & worktrees workbench panel", true, false,
       "变更请求与工作树侧栏面板"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ForgeBuiltinPlugin>(); });
}

}  // namespace dsh::plugin
