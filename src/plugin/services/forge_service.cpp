#include "plugin/services/forge_service.h"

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
    by_workspace_[std::string(workspace_utf8)] = std::move(view);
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

void ForgeService::toggleFileViewed(std::string_view workspace_utf8, std::string_view file_path) {
  {
    std::scoped_lock lk(mu_);
    if (auto it = by_workspace_.find(std::string(workspace_utf8)); it != by_workspace_.end()) {
      for (auto& f : it->second.changed_files) {
        if (f.path == file_path) {
          f.viewed = !f.viewed;
          break;
        }
      }
    }
  }
  notifyUi();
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
