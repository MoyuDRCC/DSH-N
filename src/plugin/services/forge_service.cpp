#include "plugin/services/forge_service.h"

#include "base/log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>

namespace dsh::plugin {

namespace {

std::string trimAscii(std::string_view sv) {
  size_t b = 0;
  size_t e = sv.size();
  while (b < e && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

std::string lowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string upperAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

std::string normalizeProbeHost(std::string_view platform, std::string_view host) {
  std::string h = lowerAscii(trimAscii(host));
  if (h.empty()) {
    return (platform == "gitlab") ? std::string{"gitlab.com"} : std::string{"github.com"};
  }
  return h;
}

std::string makeHostProbeKey(std::string_view platform, std::string_view host) {
  const std::string plat = lowerAscii(trimAscii(platform));
  return plat + "|" + normalizeProbeHost(plat, host);
}

}  // namespace

std::string ForgePrListFilter::cacheKey() const {
  std::string st = upperAscii(trimAscii(state));
  if (st != "OPEN" && st != "MERGED" && st != "CLOSED" && st != "ALL") st = "OPEN";
  std::string so = lowerAscii(trimAscii(sort));
  if (so != "oldest") so = "updated";
  std::string au = lowerAscii(trimAscii(author));
  if (!au.empty() && au.front() == '@') au.erase(au.begin());
  return st + "|" + so + "|" + au;
}

void ForgeService::setUiNotify(std::function<void()> fn) {
  std::scoped_lock lk(mu_);
  ui_notify_ = std::move(fn);
}

void ForgeService::bindRefreshImpl(RefreshImplFn fn) {
  std::scoped_lock lk(mu_);
  refresh_impl_ = std::move(fn);
}

void ForgeService::bindListImpl(ListImplFn fn) {
  std::scoped_lock lk(mu_);
  list_impl_ = std::move(fn);
}

void ForgeService::bindActionImpl(ActionImplFn fn) {
  std::scoped_lock lk(mu_);
  action_impl_ = std::move(fn);
}

void ForgeService::bindHostProbeImpl(HostProbeImplFn fn) {
  std::scoped_lock lk(mu_);
  host_probe_impl_ = std::move(fn);
}

void ForgeService::notifyUi() const {
  std::function<void()> cb;
  {
    std::scoped_lock lk(mu_);
    cb = ui_notify_;
  }
  if (cb) cb();
}

ForgePrView ForgeService::snapshotForWorkspace(std::string_view workspace_utf8) const {
  std::scoped_lock lk(mu_);
  auto it = by_workspace_.find(std::string(workspace_utf8));
  return it == by_workspace_.end() ? ForgePrView{} : it->second;
}

void ForgeService::requestRefresh(std::string_view session_id, std::string_view workspace_utf8) {
  RefreshImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = refresh_impl_;
  }
  if (fn && !workspace_utf8.empty()) {
    fn(std::string(session_id), std::string(workspace_utf8));
  }
}

void ForgeService::publishSnapshot(std::string_view workspace_utf8, ForgePrView view) {
  {
    std::scoped_lock lk(mu_);
    const std::string key(workspace_utf8);
    // 同一 PR/MR 且 HEAD 未变时保留已拉取的远程 Unified Diff；GitLab 同步继承本地已阅状态
    if (auto it = by_workspace_.find(key);
        it != by_workspace_.end() && view.number > 0 && it->second.number == view.number &&
        it->second.head_sha == view.head_sha) {
      if (view.unified_diff.empty() && !it->second.unified_diff.empty()) {
        view.unified_diff = std::move(it->second.unified_diff);
        view.diff_loading = it->second.diff_loading;
        view.diff_error = std::move(it->second.diff_error);
      }
      if (view.forge_kind == "gitlab" && it->second.forge_kind == "gitlab" &&
          !it->second.changed_files.empty() && !view.changed_files.empty()) {
        std::unordered_map<std::string_view, bool> prev_viewed;
        prev_viewed.reserve(it->second.changed_files.size());
        for (const auto& pf : it->second.changed_files) {
          if (pf.viewed) prev_viewed.emplace(pf.path, true);
        }
        if (!prev_viewed.empty()) {
          for (auto& nf : view.changed_files) {
            if (prev_viewed.contains(nf.path)) nf.viewed = true;
          }
        }
      }
    }
    by_workspace_[key] = std::move(view);
  }
  notifyUi();
}

ForgePrListResult ForgeService::prListSnapshot(std::string_view workspace_utf8,
                                               const ForgePrListFilter& filter) const {
  const std::string key = filter.cacheKey();
  std::scoped_lock lk(mu_);
  auto wit = pr_list_lru_.find(std::string(workspace_utf8));
  if (wit == pr_list_lru_.end()) return {};
  for (const auto& entry : wit->second) {
    if (entry.key == key) return entry.result;
  }
  return {};
}

void ForgeService::requestPrList(std::string_view session_id,
                                 std::string_view workspace_utf8,
                                 ForgePrListFilter filter,
                                 bool force_refresh) {
  if (workspace_utf8.empty()) return;
  const std::string ws_key(workspace_utf8);
  const std::string fkey = filter.cacheKey();
  ListImplFn fn;
  {
    std::scoped_lock lk(mu_);
    auto& vec = pr_list_lru_[ws_key];
    for (auto it = vec.begin(); it != vec.end(); ++it) {
      if (it->key == fkey) {
        // 命中 8 项 LRU 缓存：提升至队头；非强制刷新且已有结果或正在加载时跳过重复请求
        if (it != vec.begin()) std::rotate(vec.begin(), it, it + 1);
        if (!force_refresh && (vec.front().result.fetched_at_ms > 0 || vec.front().result.loading)) {
          return;
        }
        break;
      }
    }
    fn = list_impl_;
  }
  if (fn) {
    fn(std::string(session_id), ws_key, std::move(filter));
  }
}

void ForgeService::publishPrList(std::string_view workspace_utf8,
                                 const ForgePrListFilter& filter,
                                 ForgePrListResult result) {
  const std::string ws_key(workspace_utf8);
  const std::string fkey = filter.cacheKey();
  {
    std::scoped_lock lk(mu_);
    auto& vec = pr_list_lru_[ws_key];
    auto it = std::find_if(vec.begin(), vec.end(),
                           [&](const PrListCacheEntry& e) { return e.key == fkey; });
    if (it != vec.end()) {
      it->result = std::move(result);
      if (it != vec.begin()) std::rotate(vec.begin(), it, it + 1);
    } else {
      vec.insert(vec.begin(), PrListCacheEntry{fkey, std::move(result)});
      if (vec.size() > kPrListCacheCapacity) {
        vec.resize(kPrListCacheCapacity);
      }
    }
  }
  notifyUi();
}

bool ForgeService::mergePullRequest(std::string_view workspace_utf8,
                                    std::string_view method,
                                    std::string* err) {
  const std::string norm = method.empty() ? "merge" : lowerAscii(method);
  if (norm != "merge" && norm != "squash" && norm != "rebase") {
    if (err) *err = "Unsupported merge method: " + std::string(method);
    return false;
  }
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  return fn(std::string(workspace_utf8), "merge", norm, err);
}

bool ForgeService::markPullRequestReady(std::string_view workspace_utf8, std::string* err) {
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  return fn(std::string(workspace_utf8), "ready", {}, err);
}

bool ForgeService::rerunChecks(std::string_view workspace_utf8, std::string* err) {
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  return fn(std::string(workspace_utf8), "rerun", {}, err);
}

bool ForgeService::submitReview(std::string_view workspace_utf8,
                                std::string_view decision,
                                std::string_view body,
                                std::string* err) {
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  return fn(std::string(workspace_utf8), "review", std::string(decision) + "|" + std::string(body), err);
}

bool ForgeService::addLineComment(std::string_view workspace_utf8,
                                  std::string_view path,
                                  int line,
                                  std::string_view body,
                                  std::string* err) {
  const std::string clean_path = trimAscii(path);
  const std::string clean_body = trimAscii(body);
  if (clean_path.empty() || line <= 0 || clean_body.empty()) {
    if (err) *err = "Line comment requires file path, positive line number, and non-empty body.";
    return false;
  }
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  const nlohmann::json payload = {{"path", clean_path}, {"line", line}, {"body", clean_body}};
  return fn(std::string(workspace_utf8), "line_comment", payload.dump(), err);
}

bool ForgeService::replyComment(std::string_view workspace_utf8,
                                std::string_view comment_id,
                                std::string_view body,
                                std::string* err) {
  const std::string clean_id = trimAscii(comment_id);
  const std::string clean_body = trimAscii(body);
  if (clean_id.empty() || clean_body.empty()) {
    if (err) *err = "Reply requires comment ID and non-empty body.";
    return false;
  }
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  const nlohmann::json payload = {{"comment_id", clean_id}, {"body", clean_body}};
  return fn(std::string(workspace_utf8), "reply_comment", payload.dump(), err);
}

bool ForgeService::resolveThread(std::string_view workspace_utf8,
                                 std::string_view thread_id,
                                 bool resolved,
                                 std::string* err) {
  const std::string clean_id = trimAscii(thread_id);
  if (clean_id.empty()) {
    if (err) *err = "Resolve thread requires a non-empty thread ID.";
    return false;
  }
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  const nlohmann::json payload = {{"thread_id", clean_id}, {"resolved", resolved}};
  return fn(std::string(workspace_utf8), "resolve_thread", payload.dump(), err);
}

void ForgeService::toggleFileViewed(std::string_view workspace_utf8, std::string_view file_path) {
  bool found = false;
  bool next_viewed = false;
  int pr_number = 0;
  std::string head_sha;
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
    if (auto it = by_workspace_.find(std::string(workspace_utf8)); it != by_workspace_.end()) {
      for (auto& f : it->second.changed_files) {
        if (f.path == file_path) {
          f.viewed = !f.viewed;
          next_viewed = f.viewed;
          pr_number = it->second.number;
          head_sha = it->second.head_sha;
          found = true;
          break;
        }
      }
    }
  }
  if (!found) return;
  notifyUi();
  if (fn) {
    // 乐观更新本地状态后同步至远端，若派发同步失败立即原子回滚
    std::string err;
    if (!fn(std::string(workspace_utf8), "set_viewed",
            std::string(file_path) + "\n" + (next_viewed ? "1" : "0"), &err)) {
      DSH_LOG_WARN("forge", "Failed to dispatch set_viewed for " + std::string(file_path) +
                                (err.empty() ? std::string{} : (": " + err)));
      revertFileViewed(workspace_utf8, pr_number, head_sha, file_path, next_viewed, std::move(err));
    }
  }
}

void ForgeService::revertFileViewed(std::string_view workspace_utf8,
                                    int pr_number,
                                    std::string_view head_sha,
                                    std::string_view file_path,
                                    bool want_viewed,
                                    std::string err) {
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    auto it = by_workspace_.find(std::string(workspace_utf8));
    if (it != by_workspace_.end() && it->second.number == pr_number &&
        it->second.head_sha == head_sha) {
      for (auto& f : it->second.changed_files) {
        if (f.path == file_path) {
          if (f.viewed == want_viewed) {
            f.viewed = !want_viewed;
            changed = true;
          }
          break;
        }
      }
      if (!err.empty()) {
        it->second.last_action_error = std::move(err);
        changed = true;
      }
    }
  }
  if (changed) notifyUi();
}

bool ForgeService::checkoutPullRequest(std::string_view workspace_utf8, int pr_number, std::string* err) {
  if (pr_number <= 0) return false;
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  return fn(std::string(workspace_utf8), "checkout", std::to_string(pr_number), err);
}

bool ForgeService::changePullRequestState(std::string_view workspace_utf8, bool reopen, std::string* err) {
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  return fn(std::string(workspace_utf8), reopen ? "reopen" : "close", {}, err);
}

bool ForgeService::setAutoMerge(std::string_view workspace_utf8, bool enable, std::string* err) {
  return setAutoMergeWithMethod(workspace_utf8, enable, "merge", err);
}

bool ForgeService::setAutoMergeWithMethod(std::string_view workspace_utf8, bool enable, std::string_view method,
                                           std::string* err) {
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
  }
  if (!fn) {
    if (err) *err = "Forge plugin is not active.";
    return false;
  }
  std::string param = "off";
  if (enable) {
    std::string m = lowerAscii(method);
    if (m != "squash" && m != "rebase") m = "merge";
    param = "on|" + m;
  }
  return fn(std::string(workspace_utf8), "auto_merge", std::move(param), err);
}

void ForgeService::requestPrDiff(std::string_view workspace_utf8) {
  if (workspace_utf8.empty()) return;
  ActionImplFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = action_impl_;
    if (auto it = by_workspace_.find(std::string(workspace_utf8)); it != by_workspace_.end()) {
      it->second.diff_loading = true;
      it->second.diff_error.clear();
    }
  }
  notifyUi();
  if (!fn) {
    publishPrDiff(workspace_utf8, {}, "Forge plugin is not active.");
    return;
  }
  std::string err;
  if (!fn(std::string(workspace_utf8), "fetch_diff", {}, &err)) {
    publishPrDiff(workspace_utf8, {}, err.empty() ? "Failed to fetch PR diff." : std::move(err));
  }
}

void ForgeService::publishPrDiff(std::string_view workspace_utf8, std::string unified_diff, std::string error) {
  {
    std::scoped_lock lk(mu_);
    if (auto it = by_workspace_.find(std::string(workspace_utf8)); it != by_workspace_.end()) {
      it->second.diff_loading = false;
      it->second.diff_error = std::move(error);
      if (it->second.diff_error.empty() || !unified_diff.empty()) {
        it->second.unified_diff = std::move(unified_diff);
      }
    }
  }
  notifyUi();
}

ForgeHostProbeResult ForgeService::hostProbeSnapshot(std::string_view platform, std::string_view host) const {
  const std::string key = makeHostProbeKey(platform, host);
  std::scoped_lock lk(mu_);
  if (auto it = host_probes_.find(key); it != host_probes_.end()) {
    return it->second;
  }
  // 尚未完成首次探测时保持 host 为空，便于配置页识别为“检测中”而非“CLI 未安装”
  return {};
}

void ForgeService::requestHostProbe(std::string_view platform, std::string_view host) {
  const std::string plat = lowerAscii(trimAscii(platform));
  if (plat.empty()) return;
  const std::string norm_host = normalizeProbeHost(plat, host);
  const std::string key = plat + "|" + norm_host;
  HostProbeImplFn fn;
  {
    std::scoped_lock lk(mu_);
    auto& entry = host_probes_[key];
    entry.platform = plat;
    entry.host = norm_host;
    entry.probing = true;
    fn = host_probe_impl_;
  }
  notifyUi();
  if (fn) {
    fn(plat, norm_host);
  }
}

void ForgeService::publishHostProbe(ForgeHostProbeResult result) {
  result.platform = lowerAscii(trimAscii(result.platform));
  result.host = normalizeProbeHost(result.platform, result.host);
  result.probing = false;
  const std::string key = makeHostProbeKey(result.platform, result.host);
  {
    std::scoped_lock lk(mu_);
    host_probes_[key] = std::move(result);
  }
  notifyUi();
}

void ForgeService::requestInspectUrl(std::string_view session_id, std::string_view pr_url) {
  const std::string trimmed = trimAscii(pr_url);
  if (trimmed.empty()) return;
  requestRefresh(session_id, "url:" + trimmed);
}

std::vector<std::string> ForgeService::admittedGlabHosts() const {
  std::scoped_lock lk(mu_);
  return admitted_glab_hosts_;
}

void ForgeService::setAdmittedGlabHosts(std::vector<std::string> hosts) {
  std::scoped_lock lk(mu_);
  admitted_glab_hosts_ = std::move(hosts);
}

}  // namespace dsh::plugin
