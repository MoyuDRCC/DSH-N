#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/plugin_market_fetcher.h"
#include "plugin/services/session_ext_services.h"

#include "agent/preset_registry.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/storage_json.h"
#include "compat/zip_archive.h"
#include "exec/world/local_world.h"
#include "llm/types.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <filesystem>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

namespace {

using namespace market;

constexpr int64_t kDefaultMarketCacheTtlMs = 600'000;  // 内存索引与详情缓存默认 TTL：10 分钟
constexpr size_t kMaxRemoteDetailEntries = 64;         // 远端 README 详情内存 LRU 缓存上限
constexpr std::string_view kCurrentDshVersion =
#ifdef DSH_APP_VERSION
    DSH_APP_VERSION;
#else
    "0.4.1-alpha.1";
#endif

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct MarketVersionRecord {
  std::string version;
  std::string published_iso;
  std::string install_target;
  std::string registry;
  std::string dsh_engine;
  bool compatible = true;
  std::string compatibility_reason;
  std::string summary;
};

struct RichMarketPluginRecord {
  std::string id;
  std::string raw_name;
  std::string source_index;
  std::string title_zh;
  std::string title_en;
  std::string desc_zh;
  std::string desc_en;
  std::string author;
  std::string homepage;
  std::string repository;
  std::string repository_dir;
  std::string readme_url;
  std::string category;
  std::vector<std::string> labels;
  std::vector<std::string> keywords;
  nlohmann::json sort_keys = nlohmann::json::object();
  std::string default_version;
  std::vector<MarketVersionRecord> versions;
};

struct CachedRemoteDetail {
  MarketDetailFetchState state;
  int64_t fetched_steady_ms = 0;
};

struct RemoteDetailLruEntry {
  CachedRemoteDetail detail;
  std::list<std::string>::iterator lru_it;
};

// 自定义插件索引市场服务（支持 HTTP(S) JSON、git+https:// 仓库索引及 format:1 MarketIndex 解析）
class PluginMarketServiceImpl final : public PluginMarketService,
                                      public std::enable_shared_from_this<PluginMarketServiceImpl> {
public:
  PluginMarketServiceImpl(PluginManager* mgr,
                          std::filesystem::path data_dir,
                          std::shared_ptr<net::IHttpTransport> http,
                          ThreadPool* pool,
                          std::vector<std::string> registry_urls)
      : mgr_(mgr),
        data_dir_(std::move(data_dir)),
        http_(std::move(http)),
        pool_(pool),
        registry_urls_(std::move(registry_urls)) {
    auto init = std::make_shared<PluginMarketSnapshot>();
    init->registry_urls = registry_urls_;
    snap_ = std::move(init);
  }

  std::shared_ptr<const PluginMarketSnapshot> snapshot() const override {
    std::scoped_lock lk(mu_);
    return snap_;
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

  void updateIndexUrls(std::vector<std::string> urls) {
    bool is_empty = urls.empty();
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      registry_urls_ = std::move(urls);
      remote_details_.clear();
      remote_details_lru_.clear();
      last_loaded_steady_ms_ = 0;
      if (is_empty) {
        auto empty_snap = std::make_shared<PluginMarketSnapshot>();
        snap_ = std::move(empty_snap);
        rich_entries_.clear();
        source_metas_.clear();
        notify = ui_notify_;
      }
    }
    if (is_empty) {
      if (notify) notify();
    } else {
      refreshCatalogAsync();
    }
  }

  void ensureFreshAsync() override {
    bool should_refresh = false;
    {
      std::scoped_lock lk(mu_);
      if (!registry_urls_.empty()) {
        const int64_t now_ms = steadyNowMs();
        should_refresh = (last_loaded_steady_ms_ == 0 || (now_ms - last_loaded_steady_ms_) >= cache_ttl_ms_);
      }
    }
    if (should_refresh) refreshCatalogAsync();
  }

  void refreshCatalogAsync() override {
    std::vector<std::string> urls_copy;
    {
      std::scoped_lock lk(mu_);
      urls_copy = registry_urls_;
    }
    if (urls_copy.empty()) {
      updateIndexUrls({});
      return;
    }

    {
      std::scoped_lock lk(task_mu_);
      if (stopping_) return;
      if (refresh_inflight_) {
        refresh_queued_ = true;
        return;
      }
      refresh_inflight_ = true;
      ++active_tasks_;
    }

    // 投递线程池前建立 RAII 任务守卫，即使停机丢弃排队任务也能复位计数并唤醒排空等待
    auto self = shared_from_this();
    auto task_done = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<void> task_guard(nullptr, [self, task_done](void*) {
      if (!task_done->exchange(true, std::memory_order_acq_rel)) {
        std::scoped_lock tlk(self->task_mu_);
        self->refresh_inflight_ = false;
        self->refresh_queued_ = false;
        if (self->active_tasks_ > 0) --self->active_tasks_;
        self->task_cv_.notify_all();
      }
    });

    {
      std::function<void()> notify_start;
      {
        std::scoped_lock lk(mu_);
        auto busy = std::make_shared<PluginMarketSnapshot>(*snap_);
        busy->fetching = true;
        busy->registry_urls = urls_copy;
        snap_ = std::move(busy);
        notify_start = ui_notify_;
      }
      if (notify_start) notify_start();
    }

    auto job = [self, task_done, guard = std::move(task_guard)]() {
      while (true) {
        std::vector<std::string> batch_urls;
        {
          std::scoped_lock lk(self->mu_);
          batch_urls = self->registry_urls_;
        }
        self->performSyncCatalogFetch(batch_urls, self->stop_src_.get_token());

        std::scoped_lock tlk(self->task_mu_);
        if (self->refresh_queued_ && !self->stopping_ && !self->stop_src_.stop_requested()) {
          self->refresh_queued_ = false;
          continue;
        }
        if (!task_done->exchange(true, std::memory_order_acq_rel)) {
          self->refresh_inflight_ = false;
          if (self->active_tasks_ > 0) --self->active_tasks_;
          self->task_cv_.notify_all();
        }
        break;
      }
    };

    if (pool_) pool_->post(std::move(job));
    else job();
  }

  void ensureLoadedSync(std::stop_token call_stop) {
    std::vector<std::string> urls;
    {
      std::scoped_lock lk(mu_);
      if (registry_urls_.empty()) return;
      const int64_t now_ms = steadyNowMs();
      if (last_loaded_steady_ms_ > 0 && (now_ms - last_loaded_steady_ms_) < cache_ttl_ms_) return;
      urls = registry_urls_;
    }
    performSyncCatalogFetch(urls, call_stop);
  }

  std::vector<MarketSourceMeta> listIndexesMeta() const {
    std::scoped_lock lk(mu_);
    if (!source_metas_.empty()) return source_metas_;
    std::vector<MarketSourceMeta> out;
    for (const auto& u : registry_urls_) out.push_back({u, {}, {}, 0});
    return out;
  }

  std::vector<RichMarketPluginRecord> richEntries() const {
    std::scoped_lock lk(mu_);
    return rich_entries_;
  }

  MarketDetailFetchState getRemoteDetail(std::string_view entry_key) const override {
    std::scoped_lock lk(mu_);
    auto it = remote_details_.find(std::string(entry_key));
    if (it == remote_details_.end()) return {};
    const auto& cached = it->second.detail;
    if (cached.state.status != MarketDetailFetchState::Status::Loading &&
        cached.fetched_steady_ms > 0 &&
        (steadyNowMs() - cached.fetched_steady_ms) >= cache_ttl_ms_) {
      return {};
    }
    remote_details_lru_.splice(remote_details_lru_.begin(), remote_details_lru_, it->second.lru_it);
    return cached.state;
  }

  void fetchRemoteDetailAsync(const MarketCatalogEntry& entry) override {
    const std::string key = entry.source_registry + "\n" + entry.id;
    const auto candidates = deriveRemoteReadmeCandidateUrls(entry.readme_url, entry.repository, entry.repository_dir);
    if (candidates.empty() || !http_) {
      std::scoped_lock lk(mu_);
      putRemoteDetailLocked(key, {{MarketDetailFetchState::Status::Empty, {}, {}}, steadyNowMs()});
      return;
    }
    {
      std::scoped_lock lk(mu_);
      auto it = remote_details_.find(key);
      if (it != remote_details_.end()) {
        const auto& cached = it->second.detail;
        const bool fresh = cached.fetched_steady_ms > 0 &&
                           (steadyNowMs() - cached.fetched_steady_ms) < cache_ttl_ms_;
        if (cached.state.status == MarketDetailFetchState::Status::Loading || fresh) {
          remote_details_lru_.splice(remote_details_lru_.begin(), remote_details_lru_, it->second.lru_it);
          return;
        }
      }
      putRemoteDetailLocked(key, {{MarketDetailFetchState::Status::Loading, {}, {}}, 0});
    }
    {
      std::scoped_lock lk(task_mu_);
      if (stopping_) return;
      ++active_tasks_;
    }

    // 投递前建立 RAII 任务守卫，防止线程池停机丢弃任务导致 active_tasks_ 泄漏死锁
    auto self = shared_from_this();
    std::shared_ptr<void> task_guard(nullptr, [self](void*) {
      std::scoped_lock tlk(self->task_mu_);
      if (self->active_tasks_ > 0) --self->active_tasks_;
      self->task_cv_.notify_all();
    });

    auto job = [self, key, candidates, guard = std::move(task_guard)]() mutable {
      const auto stop = self->stop_src_.get_token();
      const auto fetched = fetchRemoteReadmeMarkdown(
          *self->http_, candidates, self->data_dir_ / "readme-cache", self->cache_ttl_ms_, stop);
      MarketDetailFetchState result;
      if (fetched.found) {
        result.status = MarketDetailFetchState::Status::Ready;
        result.markdown = fetched.markdown;
      } else if (!fetched.error.empty()) {
        result.status = MarketDetailFetchState::Status::Failed;
        result.error = fetched.error;
      } else {
        result.status = MarketDetailFetchState::Status::Empty;
      }

      std::function<void()> notify;
      {
        std::scoped_lock lk(self->mu_);
        self->putRemoteDetailLocked(key, {std::move(result), steadyNowMs()});
        notify = self->ui_notify_;
      }
      if (notify && !stop.stop_requested()) notify();
      guard.reset();
    };
    if (pool_) pool_->post(std::move(job));
    else job();
  }

  Result<std::string> installEntry(std::string_view entry_id) override {
    if (!mgr_) return Error::make(ErrorDomain::Internal, "NO_PLUGIN_MGR", "PluginManager unavailable");
    const auto s = snapshot();
    for (const auto& e : s->entries) {
      if (e.id == entry_id || llm::jsonStrOr(e.bundle_manifest, "package_name") == entry_id) {
        // 1) 远程 .dshn / .zip 压缩包安装（支持 SHA-256 校验与失败自动回滚）
        const std::string dshn_url = llm::jsonStrOr(e.bundle_manifest, "dshn_url",
                                                    llm::jsonStrOr(e.bundle_manifest, "package_url"));
        const std::string sha256 = llm::jsonStrOr(e.bundle_manifest, "sha256");
        if (!dshn_url.empty() && http_) {
          const std::filesystem::path dl_path =
              data_dir_ / "downloads" / (sanitizeBundleId(e.id) + "-" + crypto::randomUuidV4().substr(0, 8) + ".dshn");
          auto dl = downloadAndVerifyRemotePackage(*http_, dshn_url, sha256, dl_path, stop_src_.get_token());
          if (!dl) return dl.error();
          auto installed = mgr_->installPackageFile(dl.value(), true);
          std::error_code ec;
          std::filesystem::remove(dl_path, ec);
          return installed;
        }
        // 2) Git 仓库（含子目录 subdir）浅克隆安装
        const std::string git_url = llm::jsonStrOr(e.bundle_manifest, "git_url");
        if (!git_url.empty()) {
          const std::string ref = llm::jsonStrOr(e.bundle_manifest, "git_ref", "HEAD");
          const std::string subdir = llm::jsonStrOr(e.bundle_manifest, "subdir");
          const std::filesystem::path tmp_repo =
              data_dir_ / "git-cache" / ("pkg-" + crypto::randomUuidV4().substr(0, 8));
          const std::filesystem::path tmp_zip =
              data_dir_ / "git-cache" / ("pkg-" + crypto::randomUuidV4().substr(0, 8) + ".dshn");
          auto co = checkoutGitSubdirPackage(git_url, ref, subdir, tmp_repo, stop_src_.get_token());
          struct DirGuard {
            std::filesystem::path p;
            std::filesystem::path z;
            ~DirGuard() {
              std::error_code ec;
              std::filesystem::remove_all(p, ec);
              std::filesystem::remove(z, ec);
            }
          } guard{tmp_repo, tmp_zip};
          if (!co) return co.error();
          if (auto packed = compat::packDirectoryToZip(co.value(), tmp_zip); !packed) {
            return packed.error();
          }
          return mgr_->installPackageFile(tmp_zip, true);
        }
        // 3) 内联清单目录包直装
        return mgr_->installBundleSpec(e.bundle_manifest, e.extra_files, true);
      }
    }
    return Error::make(ErrorDomain::Internal, "ENTRY_NOT_FOUND", "Catalog entry not found: " + std::string(entry_id));
  }

private:
  Result<std::string> fetchOneIndexRawJson(const std::string& reg_url, std::stop_token stop) {
    if (auto git_src = tryParseGitIndexUrl(reg_url); git_src.has_value()) {
      // 1) GitHub / GitLab 优先尝试直连免克隆 Raw 文件地址
      std::string raw_http_url;
      if (git_src->host == "github.com") {
        raw_http_url = "https://raw.githubusercontent.com/" + git_src->repo_slug + "/" +
                       git_src->ref + "/" + git_src->path;
      } else if (git_src->host.find("gitlab") != std::string::npos) {
        raw_http_url = "https://" + git_src->host + "/" + git_src->repo_slug + "/-/raw/" +
                       git_src->ref + "/" + git_src->path;
      }
      if (!raw_http_url.empty() && http_) {
        net::HttpRequest req;
        req.method = "GET";
        req.url = raw_http_url;
        req.allow_redirects = true;
        req.idle_timeout_ms = 15000;
        if (auto res = http_->sendBuffered(req, stop, 2u * 1024u * 1024u);
            res && res->first.status_code >= 200 && res->first.status_code < 300) {
          return res->second;
        }
      }

      // 2) 回退：使用受限浅克隆 git clone --depth 1 --filter=blob:none --no-checkout + git show
      const std::filesystem::path tmp_dir =
          data_dir_ / "git-cache" / ("idx-" + crypto::randomUuidV4().substr(0, 8));
      std::error_code ec;
      std::filesystem::create_directories(tmp_dir.parent_path(), ec);
      struct CleanupGuard {
        std::filesystem::path p;
        ~CleanupGuard() {
          std::error_code e;
          std::filesystem::remove_all(p, e);
        }
      } cleanup{tmp_dir};

      const std::string tmp_utf8 = utf::wideToUtf8(tmp_dir.wstring());
      exec::LocalWorld world(data_dir_, agent::SandboxMode::DangerFullAccess);
      std::string clone_cmd =
          std::string(kGitSafePrefix) + "clone --quiet --depth 1 --filter=blob:none --no-checkout ";
      const bool is_sha = (git_src->ref.size() == 40 &&
                           std::all_of(git_src->ref.begin(), git_src->ref.end(),
                                       [](unsigned char c) { return std::isxdigit(c) != 0; }));
      if (git_src->ref != "HEAD" && !is_sha) {
        clone_cmd += "--branch " + shellSingleQuoteLocal(git_src->ref) + " ";
      }
      clone_cmd += "-- " + shellSingleQuoteLocal(git_src->clone_url) + " " + shellSingleQuoteLocal(tmp_utf8);
      auto cr = world.runCommand({std::move(clone_cmd), {}, 25000, 2u * 1024u * 1024u, true}, stop);
      if (!cr || cr->exit_code != 0) {
        return Error::make(ErrorDomain::Network, "GIT_INDEX_FETCH_FAILED",
                           "Failed fetching Git index repository: " + reg_url);
      }
      if (is_sha) {
        (void)world.runCommand(
            {std::string(kGitSafePrefix) + "fetch --quiet --depth 1 origin " + shellSingleQuoteLocal(git_src->ref),
             tmp_utf8, 20000, 512u * 1024u, true},
            stop);
      }
      const std::string show_ref = is_sha ? git_src->ref : "HEAD";
      auto sr = world.runCommand(
          {std::string(kGitSafePrefix) + "show " + shellSingleQuoteLocal(show_ref + ":" + git_src->path),
           tmp_utf8, 10000, 2u * 1024u * 1024u, false},
          stop);
      if (!sr || sr->exit_code != 0) {
        return Error::make(ErrorDomain::Format, "GIT_INDEX_FILE_NOT_FOUND",
                           "Index file '" + git_src->path + "' not found in " + reg_url);
      }
      return sr->stdout_text;
    }

    if (!http_) {
      return Error::make(ErrorDomain::Internal, "NO_HTTP_TRANSPORT", "HTTP transport unavailable");
    }
    net::HttpRequest req;
    req.method = "GET";
    req.url = reg_url;
    req.allow_redirects = true;
    req.idle_timeout_ms = 15000;
    auto res = http_->sendBuffered(req, stop, 2u * 1024u * 1024u);
    const std::filesystem::path cache_dir = data_dir_ / "index-cache";
    if (!res) {
      if (auto cached = readFreshDiskCache(cache_dir, reg_url, 24LL * 3600LL * 1000LL); cached.has_value()) {
        return std::move(*cached);
      }
      return res.error();
    }
    const int code = res->first.status_code;
    if (code < 200 || code >= 300) {
      if (auto cached = readFreshDiskCache(cache_dir, reg_url, 24LL * 3600LL * 1000LL); cached.has_value()) {
        return std::move(*cached);
      }
      return Error::make(ErrorDomain::Network, "INDEX_HTTP_STATUS",
                         "HTTP " + std::to_string(code) + " from " + reg_url);
    }
    writeDiskCache(cache_dir, reg_url, res->second);
    return res->second;
  }

  static bool isSafeBundleSubpath(std::string_view raw) {
    if (raw.find(':') != std::string_view::npos) return false;
    const std::filesystem::path rel = std::filesystem::path(utf::utf8ToWide(raw)).lexically_normal();
    if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory() || rel == L".") {
      return false;
    }
    std::wstring rel_lower = rel.wstring();
    for (wchar_t& ch : rel_lower) {
      if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    if (rel_lower == L"plugin.json") return false;
    for (const auto& seg : rel) {
      if (seg == L".." || seg == L".") return false;
    }
    return true;
  }

  void performSyncCatalogFetch(const std::vector<std::string>& urls, std::stop_token stop) {
    auto next = std::make_shared<PluginMarketSnapshot>();
    next->fetching = false;
    next->registry_urls = urls;
    std::vector<RichMarketPluginRecord> next_rich;
    std::vector<MarketSourceMeta> next_metas;

    for (const auto& reg_url : urls) {
      if (stop.stop_requested()) break;
      MarketSourceMeta smeta{reg_url, {}, {}, 0};
      auto raw_res = fetchOneIndexRawJson(reg_url, stop);
      if (!raw_res) {
        smeta.error = raw_res.error().message;
        if (next->last_error.empty()) next->last_error = smeta.error;
        next_metas.push_back(std::move(smeta));
        continue;
      }

      try {
        auto j = nlohmann::json::parse(raw_res.value());
        const bool is_format1 = (j.is_object() && llm::jsonIntOr(j, "format", 0) == 1);
        if (j.is_object() && j.contains("title")) {
          const auto [tz, te] = parseLocalizedText(j["title"]);
          smeta.title = !te.empty() ? te : tz;
        }
        const nlohmann::json* arr =
            j.is_array() ? &j : (j.is_object() && j.contains("plugins") && j["plugins"].is_array() ? &j["plugins"] : nullptr);
        if (!arr) {
          smeta.error = "Invalid market index JSON in " + reg_url;
          if (next->last_error.empty()) next->last_error = smeta.error;
          next_metas.push_back(std::move(smeta));
          continue;
        }

        for (const auto& item : *arr) {
          if (!item.is_object()) continue;
          const std::string raw_name = llm::jsonStrOr(item, "id", llm::jsonStrOr(item, "name"));
          if (raw_name.empty()) continue;

          std::string safe_id = llm::jsonStrOr(item, "id");
          if (safe_id.empty() || safe_id.find('/') != std::string::npos || safe_id.front() == '@') {
            safe_id = sanitizeBundleId(raw_name);
          }
          if (safe_id.empty()) continue;

          auto [t_zh, t_en] = item.contains("title") ? parseLocalizedText(item["title"], raw_name)
                                                     : std::pair<std::string, std::string>{
                                                           llm::jsonStrOr(item, "name_zh", llm::jsonStrOr(item, "name", raw_name)),
                                                           llm::jsonStrOr(item, "name_en", llm::jsonStrOr(item, "name", raw_name))};
          auto [d_zh, d_en] = item.contains("description")
                                  ? parseLocalizedText(item["description"])
                                  : std::pair<std::string, std::string>{llm::jsonStrOr(item, "desc_zh"),
                                                                        llm::jsonStrOr(item, "desc_en")};
          if (d_zh.empty()) d_zh = llm::jsonStrOr(item, "desc_zh", d_en);
          if (d_en.empty()) d_en = llm::jsonStrOr(item, "desc_en", d_zh);

          std::string author = "Custom Index";
          if (item.contains("author")) {
            author = parseLocalizedText(item["author"], "Custom Index").second;
          }

          RichMarketPluginRecord rec;
          rec.id = safe_id;
          rec.raw_name = raw_name;
          rec.source_index = reg_url;
          rec.title_zh = t_zh;
          rec.title_en = t_en;
          rec.desc_zh = d_zh;
          rec.desc_en = d_en;
          rec.author = author;
          rec.homepage = llm::jsonStrOr(item, "homepage");
          rec.readme_url = llm::jsonStrOr(item, "readme_url",
                                          llm::jsonStrOr(item, "readmeUrl", llm::jsonStrOr(item, "detail_url")));
          if (item.contains("repository")) {
            if (item["repository"].is_string()) {
              rec.repository = item["repository"].get<std::string>();
            } else if (item["repository"].is_object()) {
              rec.repository = llm::jsonStrOr(item["repository"], "url");
              rec.repository_dir = llm::jsonStrOr(item["repository"], "directory");
            }
          }
          rec.category = llm::jsonStrOr(item, "category");
          if (item.contains("metadata") && item["metadata"].is_object()) {
            const auto& md = item["metadata"];
            if (rec.category.empty()) rec.category = llm::jsonStrOr(md, "category");
            if (md.contains("labels") && md["labels"].is_array()) {
              for (const auto& lb : md["labels"]) if (lb.is_string()) rec.labels.push_back(lb.get<std::string>());
            }
            if (md.contains("keywords") && md["keywords"].is_array()) {
              for (const auto& kw : md["keywords"]) if (kw.is_string()) rec.keywords.push_back(kw.get<std::string>());
            }
            if (md.contains("sortKeys") && md["sortKeys"].is_object()) {
              rec.sort_keys = md["sortKeys"];
            }
          } else if (item.contains("labels") && item["labels"].is_array()) {
            for (const auto& lb : item["labels"]) if (lb.is_string()) rec.labels.push_back(lb.get<std::string>());
          }

          std::vector<size_t> raw_ver_indices;
          if (item.contains("versions") && item["versions"].is_array()) {
            const auto& raw_vers = item["versions"];
            for (size_t ri = 0; ri < raw_vers.size(); ++ri) {
              const auto& vj = raw_vers[ri];
              if (!vj.is_object()) continue;
              MarketVersionRecord vr;
              vr.version = llm::jsonStrOr(vj, "version");
              if (vr.version.empty()) continue;
              const int64_t ts = llm::jsonInt64Or(vj, "publishTimestamp", 0);
              vr.published_iso = ts > 0 ? compat::formatIso8601Utc(ts * 1000)
                                        : llm::jsonStrOr(vj, "publishedAt");
              if (vj.contains("source") && vj["source"].is_object()) {
                const auto& src = vj["source"];
                const std::string stype = llm::jsonStrOr(src, "type");
                if (stype == "git") {
                  const std::string gurl = llm::jsonStrOr(src, "url");
                  const std::string gsha = llm::jsonStrOr(src, "commit");
                  const std::string gpath = llm::jsonStrOr(src, "path");
                  std::string target = "git+" + (gurl.ends_with(".git") ? gurl : (gurl + ".git"));
                  if (!gsha.empty()) target += "#" + gsha;
                  if (!gpath.empty()) target += (gsha.empty() ? "#path:/" : "&path:/") + gpath;
                  vr.install_target = std::move(target);
                } else {
                  vr.install_target = raw_name + "@" + vr.version;
                  vr.registry = llm::jsonStrOr(src, "registry");
                }
              } else {
                vr.install_target = raw_name + "@" + vr.version;
              }
              if (vj.contains("engines") && vj["engines"].is_object()) vr.dsh_engine = llm::jsonStrOr(vj["engines"], "dsh");
              const auto compat = evaluateSemverRange(kCurrentDshVersion, vr.dsh_engine);
              vr.compatible = compat.compatible;
              vr.compatibility_reason = compat.reason;
              vr.summary = llm::jsonStrOr(vj, "summary", llm::jsonStrOr(vj, "changelog"));
              rec.versions.push_back(std::move(vr));
              raw_ver_indices.push_back(ri);
            }
          }
          if (rec.versions.empty()) {
            const std::string single_ver = llm::jsonStrOr(item, "version", "1.0.0");
            std::string eng_dsh;
            if (item.contains("engines") && item["engines"].is_object()) eng_dsh = llm::jsonStrOr(item["engines"], "dsh");
            const auto compat = evaluateSemverRange(kCurrentDshVersion, eng_dsh);
            rec.versions.push_back(MarketVersionRecord{
                single_ver, llm::jsonStrOr(item, "publishedAt"), raw_name + "@" + single_ver,
                {}, eng_dsh, compat.compatible, compat.reason, llm::jsonStrOr(item, "summary")});
          }

          // 优先选取首个与当前 DSH 版本兼容的版本作为默认版本，否则回退至首版本并透传不兼容原因
          size_t default_idx = 0;
          for (size_t vi = 0; vi < rec.versions.size(); ++vi) {
            if (rec.versions[vi].compatible) { default_idx = vi; break; }
          }
          const auto& chosen_ver = rec.versions[default_idx];
          rec.default_version = chosen_ver.version;

          MarketCatalogEntry e;
          e.id = safe_id;
          e.name_zh = t_zh;
          e.name_en = t_en;
          e.desc_zh = d_zh;
          e.desc_en = d_en;
          e.author = author;
          e.source_registry = reg_url;
          e.readme_url = rec.readme_url;
          e.repository = rec.repository;
          e.repository_dir = rec.repository_dir;
          e.labels = rec.labels;
          e.compatible = chosen_ver.compatible;
          e.compatibility_reason = chosen_ver.compatibility_reason;
          e.versions.reserve(rec.versions.size());
          for (const auto& vr : rec.versions) {
            e.versions.push_back({vr.version, vr.published_iso, vr.dsh_engine,
                                  vr.compatible, vr.compatibility_reason, vr.summary});
          }

          e.bundle_manifest = (item.contains("manifest") && item["manifest"].is_object())
                                  ? item["manifest"]
                                  : (!is_format1 ? item : nlohmann::json::object());
          e.bundle_manifest["id"] = safe_id;
          e.bundle_manifest["package_name"] = raw_name;
          e.bundle_manifest["version"] = rec.default_version;
          e.bundle_manifest["name_zh"] = t_zh;
          e.bundle_manifest["name_en"] = t_en;
          e.bundle_manifest["desc_zh"] = d_zh;
          e.bundle_manifest["desc_en"] = d_en;
          e.bundle_manifest["author"] = author;
          if (!rec.homepage.empty()) e.bundle_manifest["homepage"] = rec.homepage;
          if (!rec.repository.empty()) e.bundle_manifest["repository"] = rec.repository;
          if (!rec.category.empty()) e.bundle_manifest["category"] = rec.category;
          if (!rec.labels.empty()) e.bundle_manifest["labels"] = rec.labels;
          if (!chosen_ver.published_iso.empty() && !e.bundle_manifest.contains("publishedAt")) {
            e.bundle_manifest["publishedAt"] = chosen_ver.published_iso;
          }
          // 将默认版本的下载/Git 源信息同步回填至 bundle_manifest，确保 installEntry 安装真实包体
          if (is_format1 && default_idx < raw_ver_indices.size()) {
            const auto& raw_ver = item["versions"][raw_ver_indices[default_idx]];
            if (raw_ver.contains("source") && raw_ver["source"].is_object()) {
              const auto& src = raw_ver["source"];
              if (llm::jsonStrOr(src, "type") == "git") {
                if (const auto v = llm::jsonStrOr(src, "url"); !v.empty()) e.bundle_manifest["git_url"] = v;
                if (const auto v = llm::jsonStrOr(src, "commit", llm::jsonStrOr(src, "ref")); !v.empty()) e.bundle_manifest["git_ref"] = v;
                if (const auto v = llm::jsonStrOr(src, "path", llm::jsonStrOr(src, "subdir")); !v.empty()) e.bundle_manifest["subdir"] = v;
              } else {
                if (const auto v = llm::jsonStrOr(src, "dshn_url", llm::jsonStrOr(src, "url")); !v.empty()) e.bundle_manifest["dshn_url"] = v;
                if (const auto v = llm::jsonStrOr(src, "sha256"); !v.empty()) e.bundle_manifest["sha256"] = v;
              }
            }
          }

          if (item.contains("extra_files") && item["extra_files"].is_object()) {
            for (auto fit = item["extra_files"].begin(); fit != item["extra_files"].end(); ++fit) {
              if (fit.value().is_string() && isSafeBundleSubpath(fit.key())) {
                e.extra_files[fit.key()] = fit.value().get<std::string>();
              }
            }
          }

          ++smeta.plugin_count;
          next->entries.push_back(std::move(e));
          next_rich.push_back(std::move(rec));
        }
        next_metas.push_back(std::move(smeta));
      } catch (const std::exception& ex) {
        smeta.error = ex.what();
        if (next->last_error.empty()) next->last_error = smeta.error;
        next_metas.push_back(std::move(smeta));
      }
    }

    next->source_metas = next_metas;
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      snap_ = std::move(next);
      rich_entries_ = std::move(next_rich);
      source_metas_ = std::move(next_metas);
      last_loaded_steady_ms_ = steadyNowMs();
      notify = ui_notify_;
    }
    if (notify && !stop.stop_requested()) notify();
  }

  // 在持锁状态下写入远端详情缓存并按 LRU 上限淘汰最久未访问条目
  void putRemoteDetailLocked(const std::string& key, CachedRemoteDetail detail) const {
    if (auto it = remote_details_.find(key); it != remote_details_.end()) {
      it->second.detail = std::move(detail);
      remote_details_lru_.splice(remote_details_lru_.begin(), remote_details_lru_, it->second.lru_it);
      return;
    }
    while (remote_details_.size() >= kMaxRemoteDetailEntries && !remote_details_lru_.empty()) {
      remote_details_.erase(remote_details_lru_.back());
      remote_details_lru_.pop_back();
    }
    remote_details_lru_.push_front(key);
    remote_details_.emplace(key, RemoteDetailLruEntry{std::move(detail), remote_details_lru_.begin()});
  }

  PluginManager* mgr_ = nullptr;
  std::filesystem::path data_dir_;
  std::shared_ptr<net::IHttpTransport> http_;
  ThreadPool* pool_ = nullptr;
  std::vector<std::string> registry_urls_;
  int64_t cache_ttl_ms_ = kDefaultMarketCacheTtlMs;

  mutable std::mutex task_mu_;
  std::condition_variable task_cv_;
  std::stop_source stop_src_;
  bool stopping_ = false;
  bool refresh_inflight_ = false;
  bool refresh_queued_ = false;
  size_t active_tasks_ = 0;

  mutable std::mutex mu_;
  int64_t last_loaded_steady_ms_ = 0;
  std::shared_ptr<const PluginMarketSnapshot> snap_;
  std::vector<RichMarketPluginRecord> rich_entries_;
  std::vector<MarketSourceMeta> source_metas_;
  mutable std::list<std::string> remote_details_lru_;
  mutable std::unordered_map<std::string, RemoteDetailLruEntry> remote_details_;
  std::function<void()> ui_notify_;
};

// 只读插件市场检索工具（仅在 Creator 预设下对智能体启用）
class PluginMarketTool final : public agent::ITool {
public:
  explicit PluginMarketTool(std::shared_ptr<PluginMarketServiceImpl> svc, PluginManager* mgr)
      : svc_(std::move(svc)), mgr_(mgr) {}

  llm::ToolSchema schema() const override {
    return {
        "plugin_market",
        "Read-only browser for user-configured custom plugin market indexes, installable bundles, and versions.",
        {{"type", "object"},
         {"properties", {
             {"action",
              {{"type", "string"},
               {"enum", nlohmann::json::array({"list_indexes", "list_plugins", "list_versions"})},
               {"description", "Listing operation: list_indexes | list_plugins | list_versions."}}},
             {"target", {{"type", "string"}, {"description", "Optional index URL from list_indexes."}}},
             {"query", {{"type", "string"}, {"description", "Optional search query for list_plugins."}}},
             {"plugin_id", {{"type", "string"}, {"description", "Bundle id or package name for list_versions."}}},
             {"name", {{"type", "string"}, {"description", "Alias of plugin_id for list_versions."}}},
             {"offset", {{"type", "integer"}, {"description", "Zero-based pagination offset (default 0)."}}},
             {"limit", {{"type", "integer"}, {"description", "Page size from 1 to 100 (default 25)."}}},
         }},
         {"required", nlohmann::json::array({"action"})}},
    };
  }

  bool isMutating() const noexcept override { return false; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    try {
      // 插件任务由智能体模式承载；自定义预设继承 ptc 时同样开放插件市场浏览
      if (act.preset.empty()) return false;
      if (agent::AgentPresetRegistry::normalizePresetId(act.preset) == "ptc") return true;
      if (auto desc = agent::AgentPresetRegistry::shared().find(act.preset);
          desc.has_value() && !desc->isBroken() && desc->base_preset_id == "ptc") {
        return true;
      }
    } catch (...) {
    }
    return false;
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"read", "浏览插件索引", llm::jsonStrOr(args, "action"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    svc_->ensureLoadedSync(ctx.stop);
    const std::string action = llm::jsonStrOr(args, "action");
    const int offset = std::max(0, llm::jsonIntOr(args, "offset", 0));
    const int limit = std::clamp(llm::jsonIntOr(args, "limit", 25), 1, 100);

    if (action == "list_indexes") {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& im : svc_->listIndexesMeta()) {
        nlohmann::json o = {
            {"url", im.url},
            {"title", im.title.empty() ? nlohmann::json(nullptr) : nlohmann::json(im.title)},
            {"pluginCount", im.plugin_count},
        };
        if (!im.error.empty()) o["error"] = im.error;
        arr.push_back(std::move(o));
      }
      return {nlohmann::json{{"indexes", std::move(arr)}}.dump(2), false};
    }

    auto formatVersionObj = [](const MarketVersionRecord& v) -> nlohmann::json {
      nlohmann::json inst = {{"target", v.install_target}};
      if (!v.registry.empty()) inst["registry"] = v.registry;
      nlohmann::json compat = v.compatible
                                  ? nlohmann::json{{"status", "compatible"}, {"compatible", true}}
                                  : nlohmann::json{
                                        {"status", "incompatible"},
                                        {"compatible", false},
                                        {"runtimeVersion", std::string(kCurrentDshVersion)},
                                        {"requirements", {{"engines.dsh", v.dsh_engine}}},
                                        {"reason", v.compatibility_reason},
                                    };
      nlohmann::json out = {
          {"version", v.version},
          {"published", v.published_iso},
          {"compatibility", std::move(compat)},
          {"install", std::move(inst)},
      };
      if (!v.summary.empty()) out["summary"] = v.summary;
      return out;
    };

    if (action == "list_plugins") {
      const std::string target = llm::jsonStrOr(args, "target");
      const std::string q_lower = lowerAscii(trimAscii(llm::jsonStrOr(args, "query")));
      const auto all = svc_->richEntries();

      std::vector<const RichMarketPluginRecord*> matched;
      for (const auto& r : all) {
        if (!target.empty() && r.source_index != target) continue;
        if (!q_lower.empty()) {
          std::string hay = lowerAscii(r.id + " " + r.raw_name + " " + r.title_en + " " + r.title_zh + " " +
                                       r.desc_en + " " + r.desc_zh + " " + r.author + " " + r.category);
          for (const auto& lb : r.labels) hay += " " + lowerAscii(lb);
          for (const auto& kw : r.keywords) hay += " " + lowerAscii(kw);
          if (hay.find(q_lower) == std::string::npos) continue;
        }
        matched.push_back(&r);
      }

      nlohmann::json entries = nlohmann::json::array();
      const size_t start = std::min<size_t>(static_cast<size_t>(offset), matched.size());
      const size_t end = std::min<size_t>(start + static_cast<size_t>(limit), matched.size());
      for (size_t i = start; i < end; ++i) {
        const auto& r = *matched[i];
        const auto pinfo = mgr_ ? mgr_->getPluginInfo(r.id) : std::nullopt;
        nlohmann::json inst_state = pinfo.has_value()
                                        ? nlohmann::json{{"status", "installed"},
                                                         {"installedVersion", pinfo->manifest.version.empty() ? r.default_version : pinfo->manifest.version}}
                                        : nlohmann::json{{"status", "not-installed"}};
        nlohmann::json def_ver = nullptr;
        for (const auto& v : r.versions) {
          if (v.version == r.default_version) {
            def_ver = formatVersionObj(v);
            break;
          }
        }
        nlohmann::json item = {
            {"name", r.raw_name},
            {"title", r.title_en.empty() ? r.raw_name : r.title_en},
            {"labels", r.labels},
            {"sortKeys", r.sort_keys.is_object() ? r.sort_keys : nlohmann::json::object()},
            {"installation", std::move(inst_state)},
            {"defaultVersion", std::move(def_ver)},
            {"versionCount", r.versions.size()},
        };
        if (!r.desc_en.empty()) item["description"] = r.desc_en;
        if (!r.author.empty()) item["author"] = r.author;
        if (!r.homepage.empty()) item["homepage"] = r.homepage;
        if (!r.repository.empty()) item["repository"] = r.repository;
        if (!r.category.empty()) item["category"] = r.category;
        entries.push_back(std::move(item));
      }
      nlohmann::json index_title = nullptr;
      for (const auto& im : svc_->listIndexesMeta()) {
        if (target.empty() || im.url == target) {
          if (!im.title.empty()) index_title = im.title;
          break;
        }
      }
      nlohmann::json resp = {
          {"index", std::move(index_title)},
          {"entries", std::move(entries)},
          {"total", matched.size()},
          {"nextOffset", end < matched.size() ? nlohmann::json(end) : nlohmann::json(nullptr)},
      };
      return {resp.dump(2), false};
    }

    if (action == "list_versions") {
      const std::string pid = llm::jsonStrOr(args, "name", llm::jsonStrOr(args, "plugin_id"));
      const std::string target = llm::jsonStrOr(args, "target");
      if (pid.empty()) {
        return {"PLUGIN_MARKET_ARGS_ERROR: name is required for list_versions", true};
      }
      const auto all = svc_->richEntries();
      for (const auto& r : all) {
        if (!target.empty() && r.source_index != target) continue;
        if (r.id != pid && r.raw_name != pid) continue;

        nlohmann::json vers = nlohmann::json::array();
        const size_t start = std::min<size_t>(static_cast<size_t>(offset), r.versions.size());
        const size_t end = std::min<size_t>(start + static_cast<size_t>(limit), r.versions.size());
        for (size_t i = start; i < end; ++i) {
          vers.push_back(formatVersionObj(r.versions[i]));
        }
        nlohmann::json resp = {
            {"name", r.raw_name},
            {"defaultVersion", r.default_version.empty() ? nlohmann::json(nullptr) : nlohmann::json(r.default_version)},
            {"versions", std::move(vers)},
            {"total", r.versions.size()},
            {"nextOffset", end < r.versions.size() ? nlohmann::json(end) : nlohmann::json(nullptr)},
        };
        return {resp.dump(2), false};
      }
      return {"PLUGIN_MARKET_PLUGIN_NOT_FOUND: '" + pid + "' is not listed in configured indexes", true};
    }

    return {"PLUGIN_MARKET_INVALID_ACTION: Unsupported action '" + action + "'", true};
  }

private:
  std::shared_ptr<PluginMarketServiceImpl> svc_;
  PluginManager* mgr_ = nullptr;
};

class PluginMarketPlugin final : public IPlugin {
public:
  explicit PluginMarketPlugin(PluginManager* mgr) : mgr_(mgr) {}

  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (svc_) {
      svc_->updateIndexUrls(extractConfigIndexes(new_config));
    }
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    auto urls = extractConfigIndexes(ctx.config());
    svc_ = std::make_shared<PluginMarketServiceImpl>(
        mgr_, ctx.dataDir(), ctx.httpPtr(), ctx.threadPool(), urls);
    auto svc_ref = svc_;
    ctx.defer([svc_ref]() { svc_ref->shutdownAndDrain(); });

    ctx.provideService<PluginMarketService>(svc_);
    ctx.registerTool(std::make_shared<PluginMarketTool>(svc_, mgr_));
    if (!urls.empty()) {
      svc_->refreshCatalogAsync();
    }
    return Result<void>::success();
  }

private:
  PluginManager* mgr_ = nullptr;
  std::shared_ptr<PluginMarketServiceImpl> svc_;
};

constexpr const char* kMarketDetailZh = R"MD(## 功能说明

启用后在 **插件** 页面顶部新增 **发现（Discover）** 标签页，用于浏览并安装来自自定义索引源的扩展插件：

- **空索引纯净初始态**：默认不预置任何虚构或第三方目录，仅加载你在下方配置的索引源。
- **多源协议支持**：支持标准 `http(s)://.../index.json` 地址，以及 `git+https://github.com/<owner>/<repo>[.git][#<ref>][?path=index.json]` 与 `git+https://gitlab.com/...` 仓库索引地址。
- **标准 MarketIndex 格式**：完整解析 `format: 1` 多版本元数据结构（分类、标签、发布时间、版本列表）与扁平 JSON 插件清单，并在 Creator 模式下提供只读检索工具 `plugin_market`。
)MD";

constexpr const char* kMarketDetailEn = R"MD(## Overview

Adds a **Discover** tab to the **Plugins** page so you can browse and install bundles from custom plugin indexes you configure:

- **Clean empty state**: Starts with zero pre-populated entries until you add one or more index URLs.
- **HTTP(S) & Git index sources**: Supports direct `http(s)://` JSON URLs as well as `git+https://github.com/<owner>/<repo>[.git][#<ref>][?path=index.json]` and `git+https://gitlab.com/...` repository sources.
- **MarketIndex v1 & Creator tool**: Parses both `format: 1` `MarketIndex` manifests (`versions[]`, `category`, `labels`, `publishTimestamp`) and flat `plugins[]` arrays, and exposes the read-only `plugin_market` tool in Creator sessions.
)MD";

}  // namespace

void registerPluginMarketPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "plugin-market";
  m.package_name = "@deepseek-ai/dsh-experimental-plugin-market-bundle";
  m.name_zh = "自定义插件索引";
  m.name_en = "Custom plugin indexes";
  m.desc_zh = "在插件页添加“发现”标签页，从你添加的插件索引中浏览和安装插件。";
  m.desc_en = "Adds a Discover tab to Plugins, where you browse and install plugins from plugin indexes you add.";
  m.detail_zh = kMarketDetailZh;
  m.detail_en = kMarketDetailEn;
  m.icon = "puzzle";
  m.experimental = true;
  m.listed_by_default = true;
  m.default_enabled = false;
  m.config_schema = {
      {"indexes",
       "插件索引地址",
       "Plugin Index URLs",
       "输入一个或多个 HTTP(S) JSON 或 git+https:// 仓库索引地址（以逗号分隔）",
       "One or more HTTP(S) JSON or git+https:// repository index URLs (comma-separated)",
       ConfigFieldKind::StringList,
       nlohmann::json::array(),
       0,
       0,
       {}},
  };
  m.declared_components = {
      {"tool", "plugin_market", "Browse configured plugin market indexes, bundles, and versions", true, true,
       "浏览已配置的插件索引市场、扩展包与版本列表"},
      {"service", "plugin-market", "Custom plugin index catalog and Discover tab service", true, false,
       "自定义插件索引目录与“发现”标签页服务"},
  };
  PluginManager* raw_mgr = &mgr;
  mgr.registerBuiltin(std::move(m), [raw_mgr]() { return std::make_unique<PluginMarketPlugin>(raw_mgr); });
}

}  // namespace dsh::plugin
