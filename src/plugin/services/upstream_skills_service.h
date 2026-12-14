#pragma once

#include "agent/dynamic_skill_registry.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "net/http_transport.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// 固定 commit 的上游技能归档选择与完整性约束
struct UpstreamSkillSet {
  std::string repository;                // GitHub "<owner>/<repo>"
  std::string commit;                    // 固定完整 commit hash
  std::string directory;                 // 相对仓库根的保留目录（不含尾斜杠）
  std::vector<std::string> exclude;      // 相对仓库根的排除文件路径列表
  std::string license = "LICENSE";       // 必须存在的许可证相对路径
  uint64_t bytes = 0;                    // 保留文件累计字节上限
  std::string sha256;                    // 64 位小写 hex 内容级 SHA-256 摘要
};

// 上游技能注册描述（支持内嵌入口 SKILL.md 文本或磁盘路径，以及 skillsDir 离线目录覆盖）
struct UpstreamSkillsRegistration {
  std::string name;                      // 提供方唯一名，同时作为 $DSH_HOME/cache/<name>/desktop/ 目录名
  std::string entry_markdown;            // 优先使用：内嵌入口 SKILL.md 原文（含 YAML frontmatter）
  std::filesystem::path entry_file;      // 备选：entry_markdown 为空时从磁盘读取入口 SKILL.md
  UpstreamSkillSet set;
  std::optional<std::filesystem::path> skills_dir;  // 离线覆盖目录（设置后永不联网，也不清理其他目录）
  std::vector<std::string> skills_urls;             // 可选下载镜像前缀（为空使用服务默认列表）
  int64_t timeout_ms = 0;                           // 单源总超时（<=0 使用服务默认 120s）
};

// 上游技能托管服务：
// - 从固定 commit GitHub tarball 流式下载并按多源顺序回退（单源总超时 120s，禁止 HTTPS 降级）；
// - 经 compat::TarGzArchive::extractFiltered 强校单顶层目录、路径安全、无链接、必含 LICENSE、字节上限与内容级 SHA-256；
// - 通过同目录临时 staging + rename 原子发布至 $DSH_HOME/cache/<name>/desktop/skills-<sha256[:16]>；
// - 首次就绪异步 prune 旧 skills-* 目录，并将入口技能注册至 DynamicSkillRegistry（就绪后立即 invalidate）。
class UpstreamSkillsService : public std::enable_shared_from_this<UpstreamSkillsService> {
public:
  static constexpr int64_t kDefaultTimeoutMs = 120'000;

  // RAII 句柄：查询就绪态、同步等待/触发下载，析构时自动中止下载并注销动态技能提供方
  class Handle {
  public:
    Handle() = default;
    Handle(std::weak_ptr<UpstreamSkillsService> service,
           std::string name,
           std::filesystem::path directory) noexcept;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept;
    Handle& operator=(Handle&& other) noexcept;
    ~Handle();

    const std::filesystem::path& directory() const noexcept { return directory_; }
    bool installed() const;
    Result<void> install(std::stop_token stop = {});
    void unregister() noexcept;
    const std::string& name() const noexcept { return name_; }
    explicit operator bool() const noexcept { return !service_.expired() && !name_.empty(); }

  private:
    std::weak_ptr<UpstreamSkillsService> service_;
    std::string name_;
    std::filesystem::path directory_;
  };

  UpstreamSkillsService(std::filesystem::path dsh_home,
                        std::shared_ptr<net::IHttpTransport> http,
                        std::shared_ptr<agent::DynamicSkillRegistry> skill_registry,
                        ThreadPool* io_pool,
                        std::stop_token io_stop,
                        std::vector<std::string> default_skills_urls = {"https://codeload.github.com"},
                        int64_t default_timeout_ms = kDefaultTimeoutMs);
  ~UpstreamSkillsService();

  UpstreamSkillsService(const UpstreamSkillsService&) = delete;
  UpstreamSkillsService& operator=(const UpstreamSkillsService&) = delete;

  // 注册上游技能：若本地已就绪则立即对 DynamicSkillRegistry 可见并异步清理旧 pin；否则立即启动后台下载
  Result<Handle> registerSkills(UpstreamSkillsRegistration reg);
  void unregisterSkills(std::string_view name);

  // 停机收尾：中止全部在途下载并有界等待后台任务退出（供 PluginManager 停机钩子调用）
  void shutdown(int64_t max_wait_ms = 3'000);

  // 校验下载前缀是否为无凭据/无查询串/无片段的纯 HTTPS URL
  static bool isValidSkillsBaseUrl(std::string_view url) noexcept;
  // 拼接标准 GitHub commit tarball 地址：<base>/<owner>/<repo>/tar.gz/<commit>
  static std::string buildArchiveUrl(std::string_view base_url, const UpstreamSkillSet& set);

private:
  struct ActiveDownload {
    std::shared_ptr<std::stop_source> stop_src = std::make_shared<std::stop_source>();
    bool finished = false;
    Result<void> result = Result<void>::success();
  };

  struct SkillEntry {
    std::string name;
    UpstreamSkillSet set;
    std::filesystem::path directory;
    std::filesystem::path pins_dir;  // 仅缓存模式非空；skills_dir 覆盖模式为空且永不 prune
    bool offline_override = false;
    std::vector<std::string> urls;
    int64_t timeout_ms = kDefaultTimeoutMs;

    std::string skill_name;
    std::string skill_description;
    std::string skill_body;

    mutable std::mutex state_mu;
    std::condition_variable cv;
    bool retired = false;
    bool pruned = false;
    std::shared_ptr<ActiveDownload> active_download;
    agent::DynamicSkillRegistry::Registration skill_reg;

    bool isDirectoryPresent() const;
  };

  class SkillProviderImpl;

  std::shared_ptr<SkillEntry> findEntry(std::string_view name) const;
  Result<void> ensureInstalled(const std::shared_ptr<SkillEntry>& entry, std::stop_token stop);
  std::shared_ptr<ActiveDownload> beginDownloadLocked(const std::shared_ptr<SkillEntry>& entry);
  void schedulePruneIfReady(const std::shared_ptr<SkillEntry>& entry);
  Result<void> downloadAndPublish(const SkillEntry& entry, std::stop_token stop) const;

  std::filesystem::path dsh_home_;
  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<agent::DynamicSkillRegistry> skill_registry_;
  ThreadPool* io_pool_ = nullptr;
  std::stop_token io_stop_;
  std::vector<std::string> default_skills_urls_;
  int64_t default_timeout_ms_ = kDefaultTimeoutMs;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<SkillEntry>> entries_;

  struct ShutdownSync {
    std::mutex mu;
    std::condition_variable cv;
    size_t in_flight = 0;

    // 独立于服务生命周期的在途任务计数令牌：无论任务完成、取消还是被停机池丢弃均无条件递减并唤醒
    struct Token {
      std::shared_ptr<ShutdownSync> sync;
      explicit Token(std::shared_ptr<ShutdownSync> s) : sync(std::move(s)) {
        if (sync) {
          std::scoped_lock lk(sync->mu);
          ++sync->in_flight;
        }
      }
      ~Token() {
        if (!sync) return;
        std::scoped_lock lk(sync->mu);
        if (sync->in_flight > 0 && --sync->in_flight == 0) {
          sync->cv.notify_all();
        }
      }
      Token(const Token&) = delete;
      Token& operator=(const Token&) = delete;
    };
  };

  std::shared_ptr<ShutdownSync> shutdown_sync_ = std::make_shared<ShutdownSync>();
};

}  // namespace dsh::plugin
