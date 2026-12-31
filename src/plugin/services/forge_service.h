#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

struct ForgeCheckItem {
  std::string name;
  std::string state;     // "success" | "failure" | "pending" | "neutral"
  std::string workflow;
  std::string url;
};

struct ForgeChangedFileItem {
  std::string path;
  int additions = 0;
  int deletions = 0;
  bool viewed = false;
};

struct ForgePrSummaryItem {
  int number = 0;
  std::string host;
  std::string repo_slug;
  std::string title;
  std::string head_branch;
  std::string state;
  std::string author;
  std::string url;
  std::string updated_at;
  bool draft = false;
};

// 服务端 PR / MR 列表查询过滤条件（用作 8 项 LRU 缓存键）
struct ForgePrListFilter {
  std::string state = "OPEN";      // "OPEN" | "MERGED" | "CLOSED" | "ALL"
  std::string sort = "updated";    // "updated" | "oldest"
  std::string author;              // 可选作者用户名

  std::string cacheKey() const;
};

struct ForgePrListResult {
  bool loading = false;
  std::string error;
  std::vector<ForgePrSummaryItem> items;
  int64_t fetched_at_ms = 0;
};

struct ForgeReviewCommentItem {
  std::string id;
  std::string reply_to_id;  // 可回复的根评论标识（GitHub 为顶层数字 comment id，GitLab 为 discussion_id）
  std::string thread_id;    // 可解决的线程标识（GitHub 为 GraphQL PullRequestReviewThread.id，GitLab 为 discussion_id）
  std::string author;
  std::string path;
  int line = 0;
  std::string body;
  std::string created_at;
  bool resolved = false;
};

struct ForgeHostProbeResult {
  std::string platform;       // "github" | "gitlab"
  std::string host;
  bool probing = false;
  bool cli_installed = false;
  bool authenticated = false;
  std::string account;
  std::string message;
  std::string login_command;
};

struct ForgePrView {
  enum class Readiness : uint8_t {
    Idle = 0,
    Loading = 1,
    Ready = 2,
    NoChangeRequest = 3,
    Unauthenticated = 4,
    CliUnavailable = 5,
    NotGitRepo = 6,
    Error = 7,
  };

  Readiness readiness = Readiness::Idle;
  std::string forge_kind;       // "github" | "gitlab"
  std::string host;
  std::string repo_slug;        // "owner/name"
  int number = 0;
  std::string title;
  std::string url;
  std::string state;            // "OPEN" | "MERGED" | "CLOSED"
  bool draft = false;
  std::string head_branch;
  std::string base_branch;
  std::string head_sha;
  std::string base_sha;
  std::string start_sha;
  int additions = 0;
  int deletions = 0;
  std::string merge_state;
  std::string review_decision;
  std::string checks_rollup;    // "success" | "failure" | "pending" | "none"
  std::string status_message;
  std::string sign_in_command;  // e.g. "gh auth login" / "glab auth login"
  int64_t fetched_at_ms = 0;

  std::vector<ForgeCheckItem> checks;
  std::vector<ForgeReviewCommentItem> comments;
  std::vector<ForgeChangedFileItem> changed_files;
  std::vector<ForgePrSummaryItem> open_prs;

  bool action_busy = false;
  std::string last_action_error;
  bool auto_merge_enabled = false;
  std::string unified_diff;
  bool diff_loading = false;
  std::string diff_error;
};

class ForgeService {
public:
  static constexpr size_t kPrListCacheCapacity = 8;

  using RefreshImplFn = std::function<void(std::string session_id, std::string workspace_utf8)>;
  using ListImplFn =
      std::function<void(std::string session_id, std::string workspace_utf8, ForgePrListFilter filter)>;
  using ActionImplFn =
      std::function<bool(std::string workspace_utf8, std::string action, std::string param, std::string* err)>;
  using HostProbeImplFn = std::function<void(std::string platform, std::string host)>;

  void setUiNotify(std::function<void()> fn);
  void bindRefreshImpl(RefreshImplFn fn);
  void bindListImpl(ListImplFn fn);
  void bindActionImpl(ActionImplFn fn);
  void bindHostProbeImpl(HostProbeImplFn fn);

  ForgePrView snapshotForWorkspace(std::string_view workspace_utf8) const;
  void requestRefresh(std::string_view session_id, std::string_view workspace_utf8);
  void publishSnapshot(std::string_view workspace_utf8, ForgePrView view);

  // 服务端按状态/排序/作者查询 PR/MR 列表（按工作区维护 8 项 LRU 过滤结果缓存）
  ForgePrListResult prListSnapshot(std::string_view workspace_utf8, const ForgePrListFilter& filter) const;
  void requestPrList(std::string_view session_id,
                     std::string_view workspace_utf8,
                     ForgePrListFilter filter,
                     bool force_refresh = false);
  void publishPrList(std::string_view workspace_utf8,
                     const ForgePrListFilter& filter,
                     ForgePrListResult result);

  // 异步执行 PR/MR 合并、转正式就绪与重跑失败检查，完成后自动刷新快照
  bool mergePullRequest(std::string_view workspace_utf8,
                        std::string_view method = "merge",
                        std::string* err = nullptr);
  bool markPullRequestReady(std::string_view workspace_utf8, std::string* err = nullptr);
  bool rerunChecks(std::string_view workspace_utf8, std::string* err = nullptr);
  bool submitReview(std::string_view workspace_utf8,
                    std::string_view decision,  // "approve" | "request-changes" | "comment"
                    std::string_view body,
                    std::string* err = nullptr);
  bool addLineComment(std::string_view workspace_utf8,
                      std::string_view path,
                      int line,
                      std::string_view body,
                      std::string* err = nullptr);
  bool replyComment(std::string_view workspace_utf8,
                    std::string_view comment_id,
                    std::string_view body,
                    std::string* err = nullptr);
  bool resolveThread(std::string_view workspace_utf8,
                     std::string_view thread_id,
                     bool resolved,
                     std::string* err = nullptr);
  void toggleFileViewed(std::string_view workspace_utf8, std::string_view file_path);
  // 远端同步失败时单次持锁精确回滚本地已阅状态（仅匹配相同 PR/MR 与 head_sha 且当前态仍等于 want_viewed）
  void revertFileViewed(std::string_view workspace_utf8,
                        int pr_number,
                        std::string_view head_sha,
                        std::string_view file_path,
                        bool want_viewed,
                        std::string err);
  bool checkoutPullRequest(std::string_view workspace_utf8, int pr_number, std::string* err = nullptr);
  bool changePullRequestState(std::string_view workspace_utf8, bool reopen, std::string* err = nullptr);
  bool setAutoMerge(std::string_view workspace_utf8, bool enable, std::string* err = nullptr);
  // 启用自动合并时指定合并方式（merge/squash/rebase），与普通合并菜单保持一致。
  bool setAutoMergeWithMethod(std::string_view workspace_utf8, bool enable, std::string_view method,
                              std::string* err = nullptr);
  void requestPrDiff(std::string_view workspace_utf8);
  void publishPrDiff(std::string_view workspace_utf8, std::string unified_diff, std::string error);

  // GitHub / GitLab 主机 CLI 登录态异步探测（供 RowDetail 子组件配置页实时展示）
  ForgeHostProbeResult hostProbeSnapshot(std::string_view platform, std::string_view host) const;
  void requestHostProbe(std::string_view platform, std::string_view host);
  void publishHostProbe(ForgeHostProbeResult result);

  // 通过独立 PR / MR URL 拉取评审快照（快照键为 "url:<url>"，可在右侧栏独立查看）
  void requestInspectUrl(std::string_view session_id, std::string_view pr_url);
  std::vector<std::string> admittedGlabHosts() const;
  void setAdmittedGlabHosts(std::vector<std::string> hosts);

private:
  struct PrListCacheEntry {
    std::string key;
    ForgePrListResult result;
  };

  void notifyUi() const;

  mutable std::mutex mu_;
  std::function<void()> ui_notify_;
  RefreshImplFn refresh_impl_;
  ListImplFn list_impl_;
  ActionImplFn action_impl_;
  HostProbeImplFn host_probe_impl_;
  std::unordered_map<std::string, ForgePrView> by_workspace_;
  std::unordered_map<std::string, std::vector<PrListCacheEntry>> pr_list_lru_;
  std::unordered_map<std::string, ForgeHostProbeResult> host_probes_;
  std::vector<std::string> admitted_glab_hosts_;
};

}  // namespace dsh::plugin
