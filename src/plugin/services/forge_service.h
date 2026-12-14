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

// 服务端 PR / MR 列表查询过滤条件（对齐原版 0.3.0 8 项 LRU 缓存键）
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
  std::string author;
  std::string path;
  int line = 0;
  std::string body;
  std::string created_at;
  bool resolved = false;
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
};

class ForgeService {
public:
  static constexpr size_t kPrListCacheCapacity = 8;

  using RefreshImplFn = std::function<void(std::string session_id, std::string workspace_utf8)>;
  using ListImplFn =
      std::function<void(std::string session_id, std::string workspace_utf8, ForgePrListFilter filter)>;
  using ActionImplFn =
      std::function<bool(std::string workspace_utf8, std::string action, std::string param, std::string* err)>;

  void setUiNotify(std::function<void()> fn);
  void bindRefreshImpl(RefreshImplFn fn);
  void bindListImpl(ListImplFn fn);
  void bindActionImpl(ActionImplFn fn);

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
  void toggleFileViewed(std::string_view workspace_utf8, std::string_view file_path);
  bool checkoutPullRequest(std::string_view workspace_utf8, int pr_number, std::string* err = nullptr);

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
  std::unordered_map<std::string, ForgePrView> by_workspace_;
  std::unordered_map<std::string, std::vector<PrListCacheEntry>> pr_list_lru_;
  std::vector<std::string> admitted_glab_hosts_;
};

}  // namespace dsh::plugin
