#include "plugin/services/upstream_skills_service.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/tar_gz_archive.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <limits>
#include <sstream>
#include <utility>

namespace dsh::plugin {

namespace {

constexpr std::string_view kPinPrefix = "skills-";
constexpr uint64_t kMinArchiveDownloadLimitBytes = 64ULL * 1024ULL * 1024ULL;

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

std::string toLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

bool isValidSkillName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) return false;
  for (unsigned char c : name) {
    if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
  }
  return true;
}

std::string unquoteYamlScalar(std::string_view raw) {
  std::string s = trimAscii(raw);
  if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      if (s[i] == '\'' && i + 2 < s.size() && s[i + 1] == '\'') {
        out.push_back('\'');
        ++i;
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  }
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      if (s[i] == '\\' && i + 2 < s.size()) {
        ++i;
        switch (s[i]) {
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          default: out.push_back(s[i]); break;
        }
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  }
  return s;
}

struct ParsedEntrySkill {
  std::string name;
  std::string description;
  std::string body;
};

// 解析入口 SKILL.md 顶部的 YAML frontmatter（提取 name / description 及正文）
Result<ParsedEntrySkill> parseEntrySkillMarkdown(std::string_view raw, std::string_view provider_name) {
  if (raw.starts_with("\xEF\xBB\xBF")) {
    raw.remove_prefix(3);
  }
  size_t fm_start = 0;
  if (raw.starts_with("---\r\n")) {
    fm_start = 5;
  } else if (raw.starts_with("---\n")) {
    fm_start = 4;
  } else {
    return Error::make(ErrorDomain::Format, "UPSTREAM_SKILL_FRONTMATTER_MISSING",
                       std::string(provider_name) + ": entry SKILL.md requires YAML frontmatter");
  }

  size_t pos = fm_start;
  size_t fm_end = std::string_view::npos;
  size_t body_start = std::string_view::npos;
  while (pos <= raw.size()) {
    const size_t nl = raw.find('\n', pos);
    const std::string_view line_with_cr =
        (nl == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
    std::string_view line = line_with_cr;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line == "---") {
      fm_end = pos;
      body_start = (nl == std::string_view::npos) ? raw.size() : (nl + 1);
      break;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }

  if (fm_end == std::string_view::npos) {
    return Error::make(ErrorDomain::Format, "UPSTREAM_SKILL_FRONTMATTER_UNCLOSED",
                       std::string(provider_name) + ": unclosed YAML frontmatter in entry SKILL.md");
  }

  const std::string_view fm = raw.substr(fm_start, fm_end - fm_start);
  ParsedEntrySkill out;
  size_t cursor = 0;
  while (cursor < fm.size()) {
    const size_t nl = fm.find('\n', cursor);
    std::string_view line =
        (nl == std::string_view::npos) ? fm.substr(cursor) : fm.substr(cursor, nl - cursor);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    cursor = (nl == std::string_view::npos) ? fm.size() : (nl + 1);

    const std::string_view trimmed = line;
    if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ' ' || trimmed.front() == '\t') {
      continue;
    }
    const size_t colon = trimmed.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string key = trimAscii(trimmed.substr(0, colon));
    std::string val = trimAscii(trimmed.substr(colon + 1));

    // 支持 YAML 多行块标量（> / |）
    if (val == ">" || val == "|") {
      const bool folded = (val == ">");
      std::string block;
      while (cursor < fm.size()) {
        const size_t bnl = fm.find('\n', cursor);
        std::string_view bline =
            (bnl == std::string_view::npos) ? fm.substr(cursor) : fm.substr(cursor, bnl - cursor);
        if (!bline.empty() && bline.back() == '\r') bline.remove_suffix(1);
        if (!bline.empty() && bline.front() != ' ' && bline.front() != '\t') break;
        cursor = (bnl == std::string_view::npos) ? fm.size() : (bnl + 1);
        const std::string piece = trimAscii(bline);
        if (!block.empty()) block.push_back(folded ? ' ' : '\n');
        block.append(piece);
      }
      val = std::move(block);
    } else {
      val = unquoteYamlScalar(val);
    }

    if (key == "name") out.name = std::move(val);
    else if (key == "description") out.description = std::move(val);
  }

  if (!isValidSkillName(out.name) || out.description.empty()) {
    return Error::make(ErrorDomain::Format, "UPSTREAM_SKILL_FRONTMATTER_INVALID",
                       std::string(provider_name) +
                           ": entry SKILL.md frontmatter must provide valid name and description");
  }
  out.body = trimAscii(raw.substr(body_start));
  return out;
}

struct FileCleanupGuard {
  std::filesystem::path path;
  ~FileCleanupGuard() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(compat::toNativeLongPath(path), ec);
    }
  }
};

struct DirCleanupGuard {
  std::filesystem::path path;
  ~DirCleanupGuard() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(compat::toNativeLongPath(path), ec);
    }
  }
};

}  // namespace

// 注册至 DynamicSkillRegistry 的动态技能提供方：仅本地宿主且目录就绪时暴露入口技能
class UpstreamSkillsService::SkillProviderImpl final : public agent::ISkillProvider {
public:
  explicit SkillProviderImpl(std::weak_ptr<SkillEntry> entry) : entry_(std::move(entry)) {}

  std::string providerId() const override {
    if (auto e = entry_.lock()) return "upstream:" + e->name;
    return {};
  }

  std::vector<agent::DynamicSkillEntry> listSkills(const agent::SkillQueryContext& ctx) const override {
    // 上游技能缓存位于本机 $DSH_HOME/cache 且配套本机 CLI，远端宿主自动隐藏
    if (ctx.is_remote_host) return {};
    auto e = entry_.lock();
    if (!e || !e->isDirectoryPresent()) return {};

    agent::DynamicSkillEntry item;
    item.name = e->skill_name;
    item.description = e->skill_description;
    item.model_invocable = true;
    item.user_invocable = true;
    item.resource_base_kind = agent::SkillResourceBaseKind::Directory;
    item.resource_dir = e->directory;
    item.provider_id = "upstream:" + e->name;
    std::string body = e->skill_body;
    item.load_markdown = [body = std::move(body)]() -> std::optional<std::string> { return body; };
    return {std::move(item)};
  }

private:
  std::weak_ptr<SkillEntry> entry_;
};

bool UpstreamSkillsService::SkillEntry::isDirectoryPresent() const {
  std::error_code ec;
  return !directory.empty() &&
         std::filesystem::is_directory(compat::toNativeLongPath(directory), ec) && !ec;
}

UpstreamSkillsService::Handle::Handle(std::weak_ptr<UpstreamSkillsService> service,
                                      std::string name,
                                      std::filesystem::path directory) noexcept
    : service_(std::move(service)),
      name_(std::move(name)),
      directory_(std::move(directory)) {}

UpstreamSkillsService::Handle::Handle(Handle&& other) noexcept
    : service_(std::move(other.service_)),
      name_(std::move(other.name_)),
      directory_(std::move(other.directory_)) {
  other.service_.reset();
  other.name_.clear();
  other.directory_.clear();
}

UpstreamSkillsService::Handle& UpstreamSkillsService::Handle::operator=(Handle&& other) noexcept {
  if (this != &other) {
    unregister();
    service_ = std::move(other.service_);
    name_ = std::move(other.name_);
    directory_ = std::move(other.directory_);
    other.service_.reset();
    other.name_.clear();
    other.directory_.clear();
  }
  return *this;
}

UpstreamSkillsService::Handle::~Handle() {
  unregister();
}

bool UpstreamSkillsService::Handle::installed() const {
  if (name_.empty()) return false;
  auto s = service_.lock();
  if (!s || !s->alive_->load(std::memory_order_acquire)) return false;
  auto entry = s->findEntry(name_);
  return entry && entry->isDirectoryPresent();
}

Result<void> UpstreamSkillsService::Handle::install(std::stop_token stop) {
  if (name_.empty()) {
    return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_DISPOSED",
                       "Upstream skills registration is withdrawn");
  }
  auto s = service_.lock();
  if (!s || !s->alive_->load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_DISPOSED",
                       "Upstream skills registration is withdrawn");
  }
  auto entry = s->findEntry(name_);
  if (!entry) {
    return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_DISPOSED",
                       "Upstream skills registration is withdrawn");
  }
  return s->ensureInstalled(entry, stop);
}

void UpstreamSkillsService::Handle::unregister() noexcept {
  if (!name_.empty()) {
    if (auto s = service_.lock(); s && s->alive_->load(std::memory_order_acquire)) {
      try {
        s->unregisterSkills(name_);
      } catch (...) {
      }
    }
  }
  service_.reset();
  name_.clear();
  directory_.clear();
}

UpstreamSkillsService::UpstreamSkillsService(std::filesystem::path dsh_home,
                                             std::shared_ptr<net::IHttpTransport> http,
                                             std::shared_ptr<agent::DynamicSkillRegistry> skill_registry,
                                             ThreadPool* io_pool,
                                             std::stop_token io_stop,
                                             std::vector<std::string> default_skills_urls,
                                             int64_t default_timeout_ms)
    : dsh_home_(std::move(dsh_home)),
      http_(std::move(http)),
      skill_registry_(std::move(skill_registry)),
      io_pool_(io_pool),
      io_stop_(std::move(io_stop)),
      default_skills_urls_(std::move(default_skills_urls)),
      default_timeout_ms_(default_timeout_ms > 0 ? default_timeout_ms : kDefaultTimeoutMs) {
  if (default_skills_urls_.empty()) {
    default_skills_urls_.push_back("https://codeload.github.com");
  }
}

UpstreamSkillsService::~UpstreamSkillsService() {
  alive_->store(false, std::memory_order_release);
  shutdown(3'000);
}

bool UpstreamSkillsService::isValidSkillsBaseUrl(std::string_view url) noexcept {
  if (url.size() < 9 || !url.starts_with("https://")) return false;
  for (unsigned char c : url) {
    if (c <= 0x20u || c == 0x7Fu || c == '?' || c == '#' || c == '@') return false;
  }
  const std::string_view rest = url.substr(8);
  const size_t slash = rest.find('/');
  const std::string_view host_port = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
  return !host_port.empty() && host_port.front() != '[';
}

std::string UpstreamSkillsService::buildArchiveUrl(std::string_view base_url,
                                                   const UpstreamSkillSet& set) {
  std::string base(base_url);
  while (!base.empty() && base.back() == '/') base.pop_back();
  return base + "/" + set.repository + "/tar.gz/" + set.commit;
}

std::shared_ptr<UpstreamSkillsService::SkillEntry> UpstreamSkillsService::findEntry(
    std::string_view name) const {
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(name));
  return it == entries_.end() ? nullptr : it->second;
}

Result<UpstreamSkillsService::Handle> UpstreamSkillsService::registerSkills(
    UpstreamSkillsRegistration reg) {
  if (reg.name.empty()) {
    return Error::make(ErrorDomain::Format, "UPSTREAM_SKILLS_NAME_EMPTY",
                       "Upstream skills provider name must not be empty");
  }
  if (reg.set.sha256.size() < 16 || reg.set.repository.empty() || reg.set.commit.empty() ||
      reg.set.directory.empty() || reg.set.license.empty()) {
    return Error::make(ErrorDomain::Format, "UPSTREAM_SKILLS_SPEC_INVALID",
                       "Upstream skill set specification is incomplete");
  }

  std::string entry_raw = std::move(reg.entry_markdown);
  if (entry_raw.empty()) {
    if (reg.entry_file.empty()) {
      return Error::make(ErrorDomain::Format, "UPSTREAM_SKILLS_ENTRY_MISSING",
                         reg.name + ": entry SKILL.md content or path is required");
    }
    std::ifstream in(compat::toNativeLongPath(reg.entry_file), std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "UPSTREAM_SKILLS_ENTRY_UNREADABLE",
                         reg.name + ": cannot open entry SKILL.md");
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    entry_raw = ss.str();
  }

  auto parsed_entry = parseEntrySkillMarkdown(entry_raw, reg.name);
  if (!parsed_entry) return parsed_entry.error();

  auto entry = std::make_shared<SkillEntry>();
  entry->name = reg.name;
  entry->set = std::move(reg.set);
  entry->set.sha256 = toLowerAscii(entry->set.sha256);
  while (!entry->set.directory.empty() && entry->set.directory.back() == '/') {
    entry->set.directory.pop_back();
  }
  entry->skill_name = std::move(parsed_entry.value().name);
  entry->skill_description = std::move(parsed_entry.value().description);
  entry->skill_body = std::move(parsed_entry.value().body);
  entry->urls = reg.skills_urls.empty() ? default_skills_urls_ : std::move(reg.skills_urls);
  entry->timeout_ms = reg.timeout_ms > 0 ? reg.timeout_ms : default_timeout_ms_;

  const std::string pin_dir_name = std::string(kPinPrefix) + entry->set.sha256.substr(0, 16);
  if (reg.skills_dir.has_value() && !reg.skills_dir->empty()) {
    std::error_code ec;
    entry->directory = std::filesystem::weakly_canonical(*reg.skills_dir, ec);
    if (ec) entry->directory = *reg.skills_dir;
    entry->offline_override = true;
    if (!entry->isDirectoryPresent()) {
      return Error::make(ErrorDomain::Io, "UPSTREAM_SKILLS_DIR_MISSING",
                         entry->name + ": skillsDir is not an existing directory");
    }
  } else {
    entry->pins_dir = dsh_home_ / "cache" / utf::utf8ToWide(entry->name) / "desktop";
    entry->directory = entry->pins_dir / utf::utf8ToWide(pin_dir_name);
  }

  {
    std::scoped_lock lk(mu_);
    if (entries_.contains(entry->name)) {
      return Error::make(ErrorDomain::Internal, "UPSTREAM_SKILLS_DUPLICATE",
                         "Upstream skills provider already registered: " + entry->name);
    }
    entries_.emplace(entry->name, entry);
  }

  if (skill_registry_) {
    auto provider = std::make_shared<SkillProviderImpl>(entry);
    std::scoped_lock slk(entry->state_mu);
    entry->skill_reg = skill_registry_->registerProviderScoped(std::move(provider));
  }

  if (entry->isDirectoryPresent()) {
    // 离线缓存已就绪：无需联网，仅异步清理同 profile 下的陈旧 skills-* pin 目录
    schedulePruneIfReady(entry);
  } else if (!entry->offline_override && io_pool_ != nullptr && !io_stop_.stop_requested()) {
    // 加载即异步拉取上游技能，确保无头/无页面打开的会话也可自动获得技能目录
    std::scoped_lock slk(entry->state_mu);
    if (!entry->retired && !entry->active_download) {
      (void)beginDownloadLocked(entry);
    }
  }

  return Handle(weak_from_this(), entry->name, entry->directory);
}

void UpstreamSkillsService::unregisterSkills(std::string_view name) {
  std::shared_ptr<SkillEntry> entry;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(name));
    if (it == entries_.end()) return;
    entry = std::move(it->second);
    entries_.erase(it);
  }

  agent::DynamicSkillRegistry::Registration doomed_reg;
  std::shared_ptr<std::stop_source> dl_stop;
  {
    std::scoped_lock slk(entry->state_mu);
    entry->retired = true;
    doomed_reg = std::move(entry->skill_reg);
    if (entry->active_download) {
      dl_stop = entry->active_download->stop_src;
    }
  }
  doomed_reg.reset();
  if (dl_stop) dl_stop->request_stop();
  entry->cv.notify_all();
}

Result<void> UpstreamSkillsService::ensureInstalled(const std::shared_ptr<SkillEntry>& entry,
                                                    std::stop_token stop) {
  if (entry->isDirectoryPresent()) {
    schedulePruneIfReady(entry);
    return Result<void>::success();
  }
  if (stop.stop_requested() || io_stop_.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_CANCELLED",
                       "Upstream skills installation cancelled");
  }
  if (entry->offline_override) {
    return Error::make(ErrorDomain::Io, "UPSTREAM_SKILLS_DIR_MISSING",
                       entry->name + ": configured skillsDir is missing");
  }

  std::shared_ptr<ActiveDownload> dl;
  {
    std::unique_lock lk(entry->state_mu);
    if (entry->retired) {
      return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_DISPOSED",
                         "Upstream skills registration is withdrawn");
    }
    if (entry->active_download) {
      dl = entry->active_download;
    } else if (io_pool_ != nullptr) {
      dl = beginDownloadLocked(entry);
    } else {
      return Error::make(ErrorDomain::Internal, "UPSTREAM_SKILLS_NO_POOL",
                         "Connector I/O pool unavailable");
    }
  }

  // 取消当前等待者即中止在途下载并加锁后唤醒等待线程（彻底消除条件变量 Lost-Wakeup）
  std::stop_callback on_caller_stop(stop, [&]() {
    if (dl && dl->stop_src) dl->stop_src->request_stop();
    {
      std::scoped_lock lk(entry->state_mu);
    }
    entry->cv.notify_all();
  });
  std::stop_callback on_host_stop(io_stop_, [&]() {
    if (dl && dl->stop_src) dl->stop_src->request_stop();
    {
      std::scoped_lock lk(entry->state_mu);
    }
    entry->cv.notify_all();
  });

  bool retired = false;
  Result<void> dl_result = Result<void>::success();
  {
    std::unique_lock lk(entry->state_mu);
    entry->cv.wait(lk, [&]() {
      return dl->finished || entry->retired || stop.stop_requested() || io_stop_.stop_requested();
    });
    retired = entry->retired;
    dl_result = dl->result;
  }

  if (entry->isDirectoryPresent()) {
    return Result<void>::success();
  }
  if (stop.stop_requested() || io_stop_.stop_requested() || retired) {
    return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_CANCELLED",
                       "Upstream skills installation cancelled");
  }
  return dl_result;
}

std::shared_ptr<UpstreamSkillsService::ActiveDownload> UpstreamSkillsService::beginDownloadLocked(
    const std::shared_ptr<SkillEntry>& entry) {
  auto dl = std::make_shared<ActiveDownload>();
  entry->active_download = dl;

  auto token = std::make_shared<ShutdownSync::Token>(shutdown_sync_);
  auto weak_self = weak_from_this();
  io_pool_->post([weak_self, token = std::move(token), entry, dl]() mutable {
    // self 先于 scoped_token 构造，保证任务退出时先归还计数令牌再释放服务引用
    auto self = weak_self.lock();
    auto scoped_token = std::move(token);
    if (!self || !self->alive_->load(std::memory_order_acquire)) return;

    std::stop_callback host_bridge(self->io_stop_, [&dl]() { dl->stop_src->request_stop(); });
    Result<void> res = self->downloadAndPublish(*entry, dl->stop_src->get_token());
    if (!res && entry->isDirectoryPresent()) {
      // 并发进程可能已在下载失败间隙完成了同一 content-addressed 目录的原子发布
      res = Result<void>::success();
    }

    bool retired = false;
    {
      std::scoped_lock lk(entry->state_mu);
      retired = entry->retired;
      dl->result = res;
      dl->finished = true;
      if (entry->active_download == dl) {
        entry->active_download.reset();
      }
    }
    entry->cv.notify_all();

    if (res && !retired) {
      if (self->skill_registry_) {
        self->skill_registry_->invalidate();
      }
      self->schedulePruneIfReady(entry);
    } else if (!res && !retired && !dl->stop_src->stop_requested() && !self->io_stop_.stop_requested()) {
      DSH_LOG_WARN("upstream-skills", entry->name + ": upstream skills unavailable (" +
                                          res.error().code + ": " + res.error().message + ")");
    }
  });

  return dl;
}

void UpstreamSkillsService::schedulePruneIfReady(const std::shared_ptr<SkillEntry>& entry) {
  if (!entry || entry->offline_override || entry->pins_dir.empty() || !entry->isDirectoryPresent()) {
    return;
  }
  {
    std::scoped_lock lk(entry->state_mu);
    if (entry->pruned || entry->retired) return;
    entry->pruned = true;
  }

  const std::filesystem::path pins_dir = entry->pins_dir;
  const std::wstring keep_name = entry->directory.filename().wstring();
  const std::string provider_name = entry->name;

  auto doPrune = [pins_dir, keep_name, provider_name]() {
    std::error_code ec;
    for (const auto& item : std::filesystem::directory_iterator(compat::toNativeLongPath(pins_dir), ec)) {
      if (ec) break;
      const std::wstring fname = item.path().filename().wstring();
      const std::string fname_u8 = utf::wideToUtf8(fname);
      if (fname != keep_name && fname_u8.starts_with(kPinPrefix)) {
        std::error_code rm_ec;
        std::filesystem::remove_all(compat::toNativeLongPath(item.path()), rm_ec);
        if (rm_ec) {
          DSH_LOG_WARN("upstream-skills", provider_name + ": failed pruning old pin " + fname_u8);
        }
      }
    }
  };

  if (io_pool_ != nullptr && !io_stop_.stop_requested()) {
    auto token = std::make_shared<ShutdownSync::Token>(shutdown_sync_);
    auto weak_self = weak_from_this();
    io_pool_->post([weak_self, token = std::move(token), doPrune = std::move(doPrune)]() mutable {
      auto self = weak_self.lock();
      auto scoped_token = std::move(token);
      if (!self || !self->alive_->load(std::memory_order_acquire)) return;
      doPrune();
    });
  } else {
    doPrune();
  }
}

Result<void> UpstreamSkillsService::downloadAndPublish(const SkillEntry& entry,
                                                       std::stop_token stop) const {
  if (!http_) {
    return Error::make(ErrorDomain::Internal, "UPSTREAM_SKILLS_NO_HTTP",
                       "HTTP transport is not configured");
  }
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(entry.pins_dir), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "UPSTREAM_SKILLS_MKDIR_FAILED", ec.message());
  }

  const uint64_t max_download_bytes =
      std::max<uint64_t>(kMinArchiveDownloadLimitBytes,
                         entry.set.bytes > (std::numeric_limits<uint64_t>::max() / 8ULL)
                             ? kMinArchiveDownloadLimitBytes
                             : entry.set.bytes * 8ULL);
  const std::string digest16 = entry.set.sha256.substr(0, 16);

  std::optional<Error> last_err;
  for (const auto& base_url : entry.urls) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_CANCELLED",
                         "Upstream skills download cancelled");
    }
    if (!isValidSkillsBaseUrl(base_url)) {
      DSH_LOG_WARN("upstream-skills", entry.name + ": skipping invalid skillsUrl: " + base_url);
      last_err = Error::make(ErrorDomain::Format, "UPSTREAM_SKILLS_BAD_URL",
                             "Invalid HTTPS skills URL: " + base_url);
      continue;
    }

    const std::string url = buildArchiveUrl(base_url, entry.set);
    const std::string uuid = crypto::randomUuidV4().substr(0, 12);
    const std::filesystem::path tmp_tgz =
        entry.pins_dir / utf::utf8ToWide(".download-" + digest16 + "-" + uuid + ".tar.gz");
    FileCleanupGuard tgz_guard{tmp_tgz};

    // 1. 流式下载 .tar.gz 至临时文件（禁止 HTTPS 降级、强制单源 total_timeout_ms）
    std::ofstream fout(compat::toNativeLongPath(tmp_tgz), std::ios::binary | std::ios::trunc);
    if (!fout.is_open()) {
      return Error::make(ErrorDomain::Io, "UPSTREAM_SKILLS_TEMP_FAILED",
                         "Cannot create temporary archive file");
    }

    net::HttpRequest req;
    req.method = "GET";
    req.url = url;
    req.headers = {{"User-Agent", net::defaultUserAgent()}};
    req.connect_timeout_ms = 15'000;
    req.idle_timeout_ms = 30'000;
    req.total_timeout_ms = entry.timeout_ms;
    req.allow_redirects = true;
    req.forbid_https_downgrade = true;
    req.max_redirects = 5;

    uint64_t downloaded_bytes = 0;
    bool download_overflow = false;
    bool write_failed = false;
    int http_status = 0;
    req.on_headers = [&http_status](const net::HttpResponseMeta& meta) {
      http_status = meta.status_code;
    };

    auto meta = http_->sendStream(
        req,
        [&](std::string_view chunk) -> bool {
          if (stop.stop_requested()) return false;
          if (http_status >= 400) return false;
          if (downloaded_bytes + chunk.size() > max_download_bytes) {
            download_overflow = true;
            return false;
          }
          fout.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
          if (!fout) {
            write_failed = true;
            return false;
          }
          downloaded_bytes += chunk.size();
          return true;
        },
        stop);
    fout.close();

    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_CANCELLED",
                         "Upstream skills download cancelled");
    }
    if (write_failed) {
      last_err = Error::make(ErrorDomain::Io, "UPSTREAM_SKILLS_WRITE_FAILED",
                             "Failed writing downloaded skills archive");
      DSH_LOG_WARN("upstream-skills", entry.name + ": download write failed from " + base_url);
      continue;
    }
    if (download_overflow) {
      last_err = Error::make(ErrorDomain::Network, "UPSTREAM_SKILLS_ARCHIVE_TOO_LARGE",
                             "Skills archive exceeded compressed safety bound");
      DSH_LOG_WARN("upstream-skills", entry.name + ": archive exceeded size bound from " + base_url);
      continue;
    }
    if (!meta) {
      last_err = meta.error();
      DSH_LOG_WARN("upstream-skills", entry.name + ": download failed from " + base_url +
                                          " (" + meta.error().message + ")");
      continue;
    }
    if (meta.value().status_code < 200 || meta.value().status_code >= 300) {
      last_err = Error::make(ErrorDomain::Network, "UPSTREAM_SKILLS_HTTP_ERROR",
                             "HTTP " + std::to_string(meta.value().status_code) + " from " + base_url);
      DSH_LOG_WARN("upstream-skills", entry.name + ": HTTP " +
                                          std::to_string(meta.value().status_code) + " from " + base_url);
      continue;
    }

    // 2. 流式安全解压至同父目录 staging 目录并计算内容级 SHA-256
    const std::filesystem::path staging_dir =
        entry.pins_dir / utf::utf8ToWide(".skills-" + digest16 + "-" + uuid);
    DirCleanupGuard stage_guard{staging_dir};

    compat::TarGzExtractOptions extract_opts;
    extract_opts.strip_single_top_dir = true;
    extract_opts.include_prefixes = {entry.set.directory + "/"};
    extract_opts.include_exact_files = {entry.set.license};
    extract_opts.exclude_paths = entry.set.exclude;
    extract_opts.required_files = {entry.set.license};
    if (entry.set.bytes > 0) {
      extract_opts.max_total_bytes = entry.set.bytes;
    }

    std::string actual_sha256;
    auto ext_res = compat::TarGzArchive::extractFiltered(tmp_tgz, staging_dir, extract_opts, &actual_sha256);
    if (!ext_res) {
      last_err = ext_res.error();
      DSH_LOG_WARN("upstream-skills", entry.name + ": archive verification failed from " + base_url +
                                          " (" + ext_res.error().message + ")");
      continue;
    }
    if (actual_sha256 != entry.set.sha256) {
      last_err = Error::make(ErrorDomain::Sandbox, "UPSTREAM_SKILLS_DIGEST_MISMATCH",
                             "Extracted skills content SHA-256 mismatch");
      DSH_LOG_WARN("upstream-skills", entry.name + ": SHA-256 mismatch from " + base_url);
      continue;
    }

    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "UPSTREAM_SKILLS_CANCELLED",
                         "Upstream skills download cancelled");
    }

    // 3. 同磁盘原子 rename 发布至最终 content-addressed 目录
    std::error_code rename_ec;
    std::filesystem::rename(compat::toNativeLongPath(staging_dir),
                            compat::toNativeLongPath(entry.directory), rename_ec);
    if (!rename_ec) {
      stage_guard.path.clear();
      return Result<void>::success();
    }
    if (entry.isDirectoryPresent()) {
      return Result<void>::success();
    }
    last_err = Error::make(ErrorDomain::Io, "UPSTREAM_SKILLS_PUBLISH_FAILED", rename_ec.message());
    DSH_LOG_WARN("upstream-skills", entry.name + ": atomic publish failed: " + rename_ec.message());
  }

  if (last_err.has_value()) {
    return *last_err;
  }
  return Error::make(ErrorDomain::Network, "UPSTREAM_SKILLS_ALL_URLS_FAILED",
                     "Failed downloading upstream skills for " + entry.set.repository);
}

void UpstreamSkillsService::shutdown(int64_t max_wait_ms) {
  alive_->store(false, std::memory_order_release);
  std::vector<std::shared_ptr<SkillEntry>> doomed;
  {
    std::scoped_lock lk(mu_);
    for (auto& [_, e] : entries_) {
      doomed.push_back(std::move(e));
    }
    entries_.clear();
  }

  for (const auto& entry : doomed) {
    if (!entry) continue;
    agent::DynamicSkillRegistry::Registration skill_reg;
    std::shared_ptr<std::stop_source> dl_stop;
    {
      std::scoped_lock slk(entry->state_mu);
      entry->retired = true;
      skill_reg = std::move(entry->skill_reg);
      if (entry->active_download) {
        dl_stop = entry->active_download->stop_src;
      }
    }
    skill_reg.reset();
    if (dl_stop) dl_stop->request_stop();
    entry->cv.notify_all();
  }

  std::unique_lock lk(shutdown_sync_->mu);
  if (shutdown_sync_->in_flight > 0) {
    shutdown_sync_->cv.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(0, max_wait_ms)),
                                [this]() { return shutdown_sync_->in_flight == 0; });
  }
}

}  // namespace dsh::plugin
