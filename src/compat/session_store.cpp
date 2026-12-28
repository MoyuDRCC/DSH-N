#include "compat/session_store.h"
#include "compat/session_store_internal.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/session_migration.h"
#include "compat/session_migration_internal.h"
#include "compat/zstd_frames.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>

#if defined(_WIN32)
#  include <malloc.h>
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <unistd.h>
#endif

namespace dsh::compat {

using namespace session_store_detail;

SessionWriteHandle::~SessionWriteHandle() { close(); }

SessionWriteHandle::SessionWriteHandle(SessionWriteHandle&& other) noexcept
    : header_(std::move(other.header_)),
      log_path_(std::move(other.log_path_)),
      compression_(other.compression_),
      lease_(std::move(other.lease_)),
      next_seq_(other.next_seq_),
      shared_(std::move(other.shared_)),
      claim_(std::move(other.claim_)) {
  other.next_seq_ = 0;
}

SessionWriteHandle& SessionWriteHandle::operator=(SessionWriteHandle&& other) noexcept {
  if (this != &other) {
    close();
    header_ = std::move(other.header_);
    log_path_ = std::move(other.log_path_);
    compression_ = other.compression_;
    lease_ = std::move(other.lease_);
    next_seq_ = other.next_seq_;
    shared_ = std::move(other.shared_);
    claim_ = std::move(other.claim_);
    other.next_seq_ = 0;
  }
  return *this;
}

void SessionWriteHandle::close() noexcept {
  lease_.release();
  claim_.reset();
}

Result<void> SessionWriteHandle::appendEvents(const std::vector<SessionEvent>& events) {
  if (!valid()) {
    return Error::make(ErrorDomain::LockContention, "WRITE_HANDLE_CLOSED",
                       "Session write handle is closed");
  }
  if (events.empty()) return Result<void>::success();

  std::string batch;
  SessionSeq expected = next_seq_;
  for (const auto& ev : events) {
    if (ev.seq != expected) {
      return Error::make(ErrorDomain::Format, "NON_CONTIGUOUS_SEQ",
                         "Expected seq " + std::to_string(expected) +
                             " but got " + std::to_string(ev.seq));
    }
    if (isSurfaceEventType(ev.type) && std::holds_alternative<std::monostate>(ev.surface_op)) {
      return Error::make(ErrorDomain::Format, "MISSING_SURFACE_OP",
                         "Surface event missing surfaceOp: " + ev.type);
    }
    batch.append(SessionStore::serializeEvent(ev).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    batch.push_back('\n');
    ++expected;
  }

  if (compression_ == LogCompression::Zstd) {
    auto frame = compressZstdFrame(batch);
    if (!frame) return frame.error();
    auto res = appendBytesDurable(log_path_, frame.value());
    if (!res) {
      close();  // 半写已回滚，但 handle 仍失效，避免在可能残缺的日志上继续追加
      return res.error();
    }
  } else {
    auto res = appendBytesDurable(log_path_, batch);
    if (!res) {
      close();
      return res.error();
    }
  }

  next_seq_ = expected;
  if (shared_) shared_->notifier.notify(header_.id);
  return Result<void>::success();
}

Result<void> SessionWriteHandle::appendEventsChunked(std::span<const SessionEvent> events) {
  if (!valid()) {
    return Error::make(ErrorDomain::LockContention, "WRITE_HANDLE_CLOSED",
                       "Session write handle is closed");
  }
  if (events.empty()) return Result<void>::success();

  constexpr size_t kSoftFrameBytes = 32u * 1024u;
  constexpr size_t kHardFrameBytes = 128u * 1024u;
  constexpr size_t kHardFrameEvents = 128u;

  SessionSeq expected = next_seq_;
  std::string out_blob;
  std::string frame_plain;
  frame_plain.reserve(kSoftFrameBytes + 4096u);
  size_t frame_events = 0;

  auto flushFrame = [&]() -> Result<void> {
    if (frame_plain.empty()) return Result<void>::success();
    if (compression_ == LogCompression::Zstd) {
      auto zframe = compressZstdFrame(frame_plain);
      if (!zframe) return zframe.error();
      out_blob.append(zframe.value());
    } else {
      out_blob.append(frame_plain);
    }
    frame_plain.clear();
    frame_events = 0;
    return Result<void>::success();
  };

  for (size_t i = 0; i < events.size(); ++i) {
    const auto& ev = events[i];
    if (ev.seq != expected) {
      return Error::make(ErrorDomain::Format, "NON_CONTIGUOUS_SEQ",
                         "Expected seq " + std::to_string(expected) +
                             " but got " + std::to_string(ev.seq));
    }
    if (isSurfaceEventType(ev.type) && std::holds_alternative<std::monostate>(ev.surface_op)) {
      return Error::make(ErrorDomain::Format, "MISSING_SURFACE_OP",
                         "Surface event missing surfaceOp: " + ev.type);
    }
    frame_plain.append(SessionStore::serializeEvent(ev).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    frame_plain.push_back('\n');
    ++expected;
    ++frame_events;

    const bool at_boundary = (ev.type == "turn/end" || ev.type == "session/end-seed");
    const bool should_cut =
        (at_boundary && frame_plain.size() >= kSoftFrameBytes) ||
        frame_plain.size() >= kHardFrameBytes ||
        frame_events >= kHardFrameEvents ||
        (i + 1 == events.size());
    if (should_cut) {
      if (auto fr = flushFrame(); !fr) return fr.error();
    }
  }

  if (auto wr = appendBytesDurable(log_path_, out_blob); !wr) {
    close();
    return wr.error();
  }
  next_seq_ = expected;
  if (shared_) shared_->notifier.notify(header_.id);
  return Result<void>::success();
}

SessionStore::SessionStore(std::filesystem::path sessions_root, LogCompression default_compression)
    : root_(std::move(sessions_root)),
      compression_(default_compression),
      shared_(std::make_shared<SessionStoreSharedState>()) {}

SessionStore::~SessionStore() { shared_->notifier.shutdown(); }

dsh::Subscription SessionStore::subscribeFlushed(
    std::function<void(const std::vector<std::string>&)> listener) {
  auto shared = shared_;
  const uint64_t id = shared->notifier.addListener(std::move(listener));
  return dsh::Subscription([shared, id]() { shared->notifier.removeListener(id); });
}

void SessionStore::drainFlushed() { shared_->notifier.drain(); }

Result<SessionSummary> SessionStore::readHeader(const std::filesystem::path& log_path) const {
  return readHeaderImpl(log_path, 0, 0, false);
}

SessionListPreview SessionStore::readListPreview(const std::filesystem::path& log_path, size_t max_bytes) const {
  SessionListPreview out;
  const auto native_path = toNativeLongPath(log_path);
  const std::string fname = utf::wideToUtf8(log_path.filename().wstring());
  LogCompression comp = LogCompression::Zstd;
  if (!parseGenerationLogFilename(fname, comp).has_value()) return out;

  auto prefix = readPrefixBytes(native_path, 65536);
  if (!prefix || prefix.value().empty()) return out;

  std::string explicit_title;
  std::string fallback_title;
  std::string first_user;

  // 会话列表元数据：turn/start 判定非空白，user/message(source.kind=="user") 更新 lastPromptAt
  auto inspectLine = [&](std::string_view line) -> bool {
    if (line.find("\"session/title\"") == std::string_view::npos &&
        line.find("\"user/message\"") == std::string_view::npos &&
        line.find("\"turn/start\"") == std::string_view::npos) {
      return true;
    }
    auto ev = parseEventLine(line, kSessionFormatVersion);
    if (!ev) return true;
    if (ev.value().type == "turn/start") {
      out.has_turn_start = true;
      return true;
    }
    const auto& d = ev.value().data;
    if (ev.value().type == "session/title" && d.is_object() && d.contains("title") && d["title"].is_string()) {
      const std::string sk = (d.contains("source") && d["source"].is_object())
                                 ? d["source"].value("kind", std::string{})
                                 : std::string{};
      if (sk == "fallback") {
        fallback_title = d["title"].get<std::string>();
      } else {
        explicit_title = d["title"].get<std::string>();
      }
      return true;
    }
    if (ev.value().type == "user/message" && d.is_object()) {
      std::string kind = "user";
      if (d.contains("source") && d["source"].is_object()) {
        kind = d["source"].value("kind", std::string{"user"});
      }
      if (kind == "user") {
        if (ev.value().time_ms > out.last_prompt_at_ms) {
          out.last_prompt_at_ms = ev.value().time_ms;
        }
        if (first_user.empty() && d.contains("content") && d["content"].is_array() && !d["content"].empty() &&
            d["content"][0].is_object() && d["content"][0].contains("text") && d["content"][0]["text"].is_string()) {
          const std::string txt = d["content"][0]["text"].get<std::string>();
          if (!txt.starts_with("<system-reminder>") && !txt.starts_with("Time sampled while preparing turn ")) {
            first_user = txt;
          }
        }
      }
    }
    return true;
  };

  if (comp == LogCompression::Zstd) {
    (void)forEachZstdFrame(prefix.value(), [&](size_t frame_idx, std::string_view text, bool) {
      if (frame_idx == 0) return true;
      size_t start = 0;
      while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        if (end > start && !inspectLine(text.substr(start, end - start))) {
          return false;
        }
        start = end + 1;
      }
      return true;
    });
  } else {
    const std::string_view text(reinterpret_cast<const char*>(prefix.value().data()), prefix.value().size());
    size_t start = text.find('\n');
    start = (start == std::string_view::npos) ? text.size() : (start + 1);
    while (start < text.size()) {
      const size_t end = text.find('\n', start);
      if (end == std::string_view::npos) break;
      if (end > start && !inspectLine(text.substr(start, end - start))) break;
      start = end + 1;
    }
  }

  const std::string& raw_title =
      !explicit_title.empty() ? explicit_title : (!fallback_title.empty() ? fallback_title : first_user);
  out.title = raw_title.empty() ? std::string{} : utf::truncateUtf8Safe(raw_title, max_bytes);
  return out;
}

std::string SessionStore::readTitlePreview(const std::filesystem::path& log_path, size_t max_bytes) const {
  return readListPreview(log_path, max_bytes).title;
}

std::vector<std::filesystem::path> SessionStore::listProjectDirs() const {
  std::vector<std::filesystem::path> dirs;
  std::error_code ec;
  const auto native_root = toNativeLongPath(root_);
  if (!std::filesystem::exists(native_root, ec)) return dirs;
  for (const auto& proj_entry : std::filesystem::directory_iterator(native_root, ec)) {
    std::error_code dec;
    if (!proj_entry.is_directory(dec) || dec) continue;
    const std::string name = utf::wideToUtf8(proj_entry.path().filename().wstring());
    // 跳过原子写入暂存目录与删除中的会话目录；迭代期间并发消失的目录直接忽略
    if (name.starts_with(".dsh-mkdir-") || name.find("~deleting-") != std::string::npos) continue;
    dirs.push_back(stripNativeLongPathPrefix(proj_entry.path()));
  }
  return dirs;
}

std::vector<SessionSummary> SessionStore::listSessionsInProjectDir(
    const std::filesystem::path& project_dir) const {
  std::vector<SessionSummary> out;
  std::error_code ec;
  const auto native_proj = toNativeLongPath(project_dir);
  std::vector<std::filesystem::path> stale_deleting;
  for (const auto& sess_entry : std::filesystem::directory_iterator(native_proj, ec)) {
    std::error_code dec;
    if (!sess_entry.is_directory(dec) || dec) continue;
    const std::string name = utf::wideToUtf8(sess_entry.path().filename().wstring());
    if (name.starts_with(".dsh-mkdir-")) continue;
    if (name.find("~deleting-") != std::string::npos) {
      stale_deleting.push_back(stripNativeLongPathPrefix(sess_entry.path()));
      continue;
    }
    auto latest = findLatestGenerationInDir(sess_entry.path());
    if (!latest.has_value()) continue;
    auto hdr = readHeaderImpl(latest->path, latest->file_bytes, latest->modified_ms, latest->has_stat);
    if (hdr) {
      out.push_back(std::move(hdr.value()));
    }
  }
  // 删除中断残留目录在扫描后尽力清理；失败仅记日志，下次扫描重试
  for (const auto& stale : stale_deleting) {
    std::error_code rm_ec;
    std::filesystem::remove_all(toNativeLongPath(stale), rm_ec);
    if (rm_ec) DSH_LOG_DEBUG("compat", "Failed cleaning deleting session dir: " + utf::wideToUtf8(stale.wstring()));
  }
  return out;
}

Result<std::vector<SessionSummary>> SessionStore::listSessions() const {
  std::vector<SessionSummary> out;
  for (const auto& proj_dir : listProjectDirs()) {
    auto batch = listSessionsInProjectDir(proj_dir);
    out.insert(out.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
  }
  std::sort(out.begin(), out.end(), [](const SessionSummary& a, const SessionSummary& b) {
    if (a.modified_ms != b.modified_ms) return a.modified_ms > b.modified_ms;
    return a.header.id < b.header.id;
  });
  return out;
}

std::optional<SessionSummary> SessionStore::findSessionById(std::string_view session_id) const {
  if (session_id.empty()) return std::nullopt;
  std::error_code ec;
  const auto native_root = toNativeLongPath(root_);
  if (!std::filesystem::exists(native_root, ec) || ec) return std::nullopt;

  // 按与 sessionDir() 一致的段编码在各工作区键下纯 stat 探测单会话目录，避免全盘扫描
  const std::wstring seg_w = utf::utf8ToWide(encodeSegment(session_id));
  for (const auto& proj_entry : std::filesystem::directory_iterator(native_root, ec)) {
    std::error_code pec;
    if (!proj_entry.is_directory(pec) || pec) continue;
    const std::string pname = utf::wideToUtf8(proj_entry.path().filename().wstring());
    if (pname.starts_with(".dsh-mkdir-") || pname.find("~deleting-") != std::string::npos) continue;
    const auto cand_dir = toNativeLongPath(proj_entry.path() / seg_w);
    std::error_code dec;
    if (!std::filesystem::is_directory(cand_dir, dec) || dec) continue;
    auto latest = findLatestGenerationInDir(cand_dir);
    if (!latest.has_value()) continue;
    auto hdr = readHeaderImpl(latest->path, latest->file_bytes, latest->modified_ms, latest->has_stat);
    if (hdr && hdr.value().header.id == session_id) {
      return std::move(hdr.value());
    }
  }
  return std::nullopt;
}
namespace {

// 迁移专用物理日志读取：严格逐行 JSON 解析（不做旧版宽容修复），残帧/残行一律拒绝
struct MigrationPhysicalLog {
  nlohmann::json header;
  std::vector<nlohmann::json> rows;
};

Result<MigrationPhysicalLog> readPhysicalLogForMigration(const std::filesystem::path& native_path, LogCompression comp) {
  MigrationPhysicalLog out;
  bool header_done = false;
  std::optional<Error> err;
  auto feed = [&](std::string_view raw) {
    if (err.has_value()) return;
    if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);
    if (raw.empty()) return;
    nlohmann::json j;
    try {
      j = nlohmann::json::parse(raw);
    } catch (const std::exception& e) {
      err = Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED",
                        std::string("Session migration source line is not valid JSON: ") + e.what());
      return;
    }
    if (!header_done) {
      out.header = std::move(j);
      header_done = true;
    } else {
      out.rows.push_back(std::move(j));
    }
  };
  auto torn = [&]() -> Result<MigrationPhysicalLog> {
    return Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED",
                       "Session migration refused: source has a torn tail");
  };
  if (comp == LogCompression::Zstd) {
    // 允许一条 JSONL 记录跨 Zstd 帧：按帧顺序把明文视为连续字节流，只有遇到换行才切成一条记录；
    // 帧尾残留的半行留在 carry 等下一帧续上。EOF 仍无换行才是 torn tail。
    std::string carry;
    auto consume = [&](std::string_view chunk) {
      while (!chunk.empty() && !err.has_value()) {
        const size_t nl = chunk.find('\n');
        if (nl == std::string_view::npos) {
          carry.append(chunk);
          return;
        }
        if (carry.empty()) {
          feed(chunk.substr(0, nl));
        } else {
          carry.append(chunk.substr(0, nl));
          feed(carry);
          carry.clear();
        }
        chunk.remove_prefix(nl + 1);
      }
    };
    auto zsum = forEachZstdFileFrameWithSpan(
        native_path,
        [&](size_t frame_idx, const ZstdFrameSpan& span, std::string_view text) -> bool {
          if (span.is_salvaged_tail) {
            err = Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED",
                              "Session migration refused: source has a torn tail");
            return false;
          }
          (void)frame_idx;
          consume(text);
          return !err.has_value();
        });
    if (!zsum) return zsum.error();
    if (err.has_value()) return *err;
    if (zsum.value().has_torn_tail) return torn();
    if (!carry.empty()) return torn();
  } else {
    auto all = readAllBytes(native_path);
    if (!all) return all.error();
    const std::string_view text(reinterpret_cast<const char*>(all.value().data()), all.value().size());
    if (!text.empty() && text.back() != '\n') return torn();
    size_t start = 0;
    while (start < text.size()) {
      const size_t nl = text.find('\n', start);
      if (nl == std::string_view::npos) break;
      feed(text.substr(start, nl - start));
      if (err.has_value()) return *err;
      start = nl + 1;
    }
  }
  if (err.has_value()) return *err;
  if (!header_done) {
    return Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED", "Session log has no header line");
  }
  return out;
}

// 旧版 DSH-N 无迁移改写留下的“伪 v4”遗留语义证据：v4 原生写入不会产生这些形态
bool v4MessageHasPluginSource(const nlohmann::json& message) {
  if (!message.is_object()) return false;
  const auto src = message.find("source");
  return src != message.end() && src->is_object() && src->contains("kind") && (*src)["kind"] == "plugin";
}

bool looksLikeUnmigratedV4(const SessionEvent& ev) {
  const std::string& t = ev.type;
  if (t == "assistant/chunk" || t == "steering/message" || t == "text-chunks" || t == "reasoning-chunks" ||
      t == "tool-call-chunks" || t == "compact/start" || t == "compact/summary" || t == "compact/end" ||
      t == "compact/prune" || t == "tool/code-dispatch" || t == "tool/code-dispatch-start") {
    return true;
  }
  if (!ev.data.is_object()) return false;
  const auto& d = ev.data;
  if (t == "tool/result") {
    const auto m = d.find("message");
    if (m == d.end() || !m->is_object()) return true;
    if (!m->contains("role") || (*m)["role"] != "tool") return true;
    if (m->contains("content") && (*m)["content"].is_array()) {
      for (const auto& block : (*m)["content"]) {
        if (block.is_object() && block.contains("type") && block["type"] == "tool-result") return true;
      }
    }
    return false;
  }
  if (t == "assistant/message") {
    if (!d.contains("stream")) return true;
    return d.contains("message") && v4MessageHasPluginSource(d["message"]);
  }
  if (t == "user/message") return v4MessageHasPluginSource(d);
  if (t == "system/message" || t == "developer/message") return d.contains("message") && v4MessageHasPluginSource(d["message"]);
  if (t == "request/header") return d.contains("header") && d["header"].is_object() && d["header"].contains("system");
  if (t == "agent/inbox/spliced" || t == "session/title-llm-request") {
    const char* key = t == "agent/inbox/spliced" ? "inserted" : "messages";
    if (d.contains(key) && d[key].is_array()) {
      for (const auto& message : d[key]) {
        if (v4MessageHasPluginSource(message)) return true;
      }
    }
  }
  return false;
}

// 收集某个会话的外部历史子会话证据：同一 sessions 根下所有 origin=subagent 且 parentSession==父会话 id 的会话。
// 形状同 historicalChildCatalogSource / prepareCatalogFacts：
// {childId, childCreatedAt, descriptorCount, descriptor, sourcePath}。
// 子会话损坏/解码失败时仍保留其身份（descriptorCount:0, descriptor:null），迁移会落成 mode:"unknown" 的目录条目。
std::vector<nlohmann::json> collectHistoricalChildFacts(const SessionStore& store, const std::string& parent_id) {
  std::vector<nlohmann::json> facts;
  for (const auto& project_dir : store.listProjectDirs()) {
    for (const auto& summary : store.listSessionsInProjectDir(project_dir)) {
      const SessionHeader& h = summary.header;
      if (h.id == parent_id || h.origin != std::optional<std::string>("subagent") ||
          h.parent_session != std::optional<SessionId>(parent_id)) {
        continue;
      }
      const std::string source_path = utf::wideToUtf8(summary.log_path.wstring());
      nlohmann::json unavailable = {{"childId", h.id},
                                    {"childCreatedAt", h.created_at_ms},
                                    {"descriptorCount", 0},
                                    {"descriptor", nullptr},
                                    {"sourcePath", source_path}};

      // 把子会话解到 v4 只为读取继承截点之后、属于它自己的 subagent/descriptor（不为其递归收集子会话证据）
      std::vector<SessionEvent> events;
      uint64_t inherited = 0;
      bool decoded = false;
      if (h.version == kSessionFormatVersion) {
        auto loaded = store.readSession(summary.log_path);
        if (loaded) {
          events = std::move(loaded.value().events);
          inherited = loaded.value().inherited_event_count;
          decoded = true;
        }
      } else {
        LogCompression comp = LogCompression::Zstd;
        if (parseGenerationLogFilename(utf::wideToUtf8(summary.log_path.filename().wstring()), comp).has_value()) {
          auto phys = readPhysicalLogForMigration(toNativeLongPath(summary.log_path), comp);
          if (phys) {
            auto migrated = migrateSessionToV4(phys.value().header, phys.value().rows);
            if (migrated) {
              inherited = migrated.value().inherited_event_count;
              events = std::move(migrated.value().events);
              decoded = true;
            }
          }
        }
      }
      if (!decoded) {
        DSH_LOG_WARN("compat", "catalog evidence for child " + h.id + " could not be decoded; keeping identity only");
        facts.push_back(std::move(unavailable));
        continue;
      }

      int64_t descriptor_count = 0;
      nlohmann::json descriptor = nullptr;
      for (const auto& ev : events) {
        if (ev.type != "subagent/descriptor" || ev.seq < inherited) continue;
        if (descriptor_count == 0) descriptor = ev.data;
        ++descriptor_count;
      }
      nlohmann::json source = {{"childId", h.id},
                               {"childCreatedAt", h.created_at_ms},
                               {"descriptorCount", descriptor_count},
                               {"descriptor", descriptor},
                               {"sourcePath", source_path}};
      bool usable = true;
      try {
        (void)migration_detail::childCatalogFact(source);
      } catch (const migration_detail::MigrationFailure& failure) {
        usable = false;
        DSH_LOG_WARN("compat", "catalog evidence for child " + h.id + " rejected: " + failure.error.message);
      }
      facts.push_back(usable ? std::move(source) : std::move(unavailable));
    }
  }
  return facts;
}

// 流式 SHA-256（十六进制小写），用于核对迁移标记记录的 v4 摘要
std::optional<std::string> sha256FileHex(const std::filesystem::path& path) {
  std::ifstream in(toNativeLongPath(path), std::ios::binary);
  if (!in.is_open()) return std::nullopt;
  crypto::Sha256 hasher;
  std::array<char, 64 * 1024> buf{};
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const std::streamsize got = in.gcount();
    if (got > 0) hasher.update(buf.data(), static_cast<size_t>(got));
  }
  return crypto::toHexLower(hasher.finalize());
}

// 一次性迁移标记 <v4 文件名>.migrated.json：证明该 v4 是本存储从旧 generation 迁移发布的产物
struct MigrationMarker {
  std::filesystem::path v4_path;
  std::string v4_file;
  std::optional<std::string> v4_sha256;
};

// 找出目录中有效的迁移标记：JSON 合法、v4File 是合法 v4 generation 文件名且该文件确实存在（否则视为陈旧标记）。
// 同时存在多枚时优先指向当前默认压缩格式的那枚。
std::optional<MigrationMarker> findMigrationMarker(const std::filesystem::path& dir,
                                                    const std::string& preferred_v4_file) {
  std::optional<MigrationMarker> best;
  bool best_preferred = false;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(toNativeLongPath(dir), ec)) {
    std::error_code fec;
    if (!entry.is_regular_file(fec) || fec) continue;
    const std::string name = utf::wideToUtf8(entry.path().filename().wstring());
    if (!name.ends_with(".migrated.json")) continue;
    auto bytes = readAllBytes(stripNativeLongPathPrefix(entry.path()));
    if (!bytes) continue;
    nlohmann::json j;
    try {
      const std::string text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
      j = nlohmann::json::parse(text);
    } catch (const std::exception&) {
      continue;
    }
    if (!j.is_object() || !j.contains("v4File") || !j["v4File"].is_string()) continue;
    const std::string v4_file = j["v4File"].get<std::string>();
    if (v4_file.empty() || v4_file == "." || v4_file == ".." || v4_file.find('/') != std::string::npos ||
        v4_file.find('\\') != std::string::npos) {
      continue;
    }
    LogCompression mc = LogCompression::Zstd;
    const auto mv = parseGenerationLogFilename(v4_file, mc);
    if (!mv.has_value() || *mv != kSessionFormatVersion) continue;
    std::error_code e2;
    const auto v4_path = dir / v4_file;
    if (!std::filesystem::is_regular_file(toNativeLongPath(v4_path), e2) || e2) continue;
    const bool preferred = v4_file == preferred_v4_file;
    if (best.has_value() && (best_preferred || !preferred)) continue;
    MigrationMarker marker;
    marker.v4_path = v4_path;
    marker.v4_file = v4_file;
    if (j.contains("v4Sha256") && j["v4Sha256"].is_string()) marker.v4_sha256 = j["v4Sha256"].get<std::string>();
    best = std::move(marker);
    best_preferred = preferred;
  }
  return best;
}

}  // namespace

Result<SessionWriteHandle> SessionStore::openForWrite(
    const std::filesystem::path& log_path,
    const std::function<bool(SessionEvent&&)>& on_event,
    uint64_t* out_inherited_event_count) {
  const auto dir = log_path.parent_path();
  auto lease = SessionWriteLease::tryAcquire(dir);
  if (!lease) return lease.error();

  // 先读首帧 header 判定源格式：v0–v3 必须先走完整相邻迁移链；只有 v4 才进入现行流式校验路径
  auto head = readHeader(log_path);
  if (!head) return head.error();
  const int source_version = head.value().header.version;
  const std::string session_id = head.value().header.id;
  const std::string canonical_v4_name = generationLogFilename(kSessionFormatVersion, compression_);
  auto claim = shared_->tryClaim(session_id, shared_);
  if (!claim) {
    return Error::make(ErrorDomain::LockContention, "SESSION_ALREADY_OWNED",
                       "Session " + session_id + " is already owned by this process",
                       /*retryable=*/true);
  }

  // 旧 DSH-N 伪 v4 的显式恢复（R3-2）：存在更早 generation 且 v4 残留旧语义时，
  // 先把现有 v4 备份为 .pre-recovery-<sha16>.bak，再从旧 generation 重迁发布并写标记。
  std::optional<std::filesystem::path> recovery_source;
  auto has_legacy_v4_semantics = [&](const std::filesystem::path& v4_log) {
    bool evidence = false;
    (void)scanSession(v4_log, [&](SessionEvent&& ev) {
      if (looksLikeUnmigratedV4(ev)) {
        evidence = true;
        return false;
      }
      return true;
    });
    return evidence;
  };
  auto backupLegacyV4 = [&](const std::filesystem::path& v4_log) -> Result<void> {
    auto bytes = readAllBytes(v4_log);
    if (!bytes) return bytes.error();
    const std::string text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
    const auto backup = v4_log.parent_path() /
                        (v4_log.filename().string() + ".pre-recovery-" + crypto::sha256Hex(text).substr(0, 16) + ".bak");
    auto res = writeFileAtomic(backup, text, false);
    if (res) DSH_LOG_WARN("compat", "Legacy v4 backed up to " + backup.filename().string() + " before re-migration");
    return res;
  };

  // v4 打开/校验路径（给定一份 v4 日志文件）。marked=true 表示该文件有一次性迁移标记兜底，跳过伪 v4 语义探测。
  auto open_v4 = [&](const std::filesystem::path& v4_log, bool marked) -> Result<SessionWriteHandle> {
    // 伪 v4 体检：若目录里仍有更早 generation，而这份 v4 残留旧语义（未迁移直接改 header），
    // 则拒绝写入：没有迁移标记时绝不自动用旧 generation 覆盖/替换现有 v4（R2-1）。
    if (!marked) {
      std::error_code ec;
      std::optional<LatestGenerationEntry> lower;
      for (const auto& entry : std::filesystem::directory_iterator(toNativeLongPath(dir), ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = utf::wideToUtf8(entry.path().filename().wstring());
        LogCompression c = LogCompression::Zstd;
        const auto v = parseGenerationLogFilename(name, c);
        if (!v.has_value() || *v >= kSessionFormatVersion) continue;
        if (!lower.has_value() || *v > lower->version || (*v == lower->version && c == LogCompression::Zstd)) {
          LatestGenerationEntry cand;
          cand.version = *v;
          cand.path = stripNativeLongPathPrefix(entry.path());
          lower = std::move(cand);
        }
      }
      if (lower.has_value()) {
        if (has_legacy_v4_semantics(v4_log)) {
          DSH_LOG_WARN("compat", "Refusing write to un-marked v4 generation with legacy semantics id=" + session_id +
                                     " v4=" + v4_log.filename().string());
          auto bk = backupLegacyV4(v4_log);
          if (!bk) return bk.error();
          recovery_source = lower->path;
          return Error::make(ErrorDomain::Format, "SESSION_MIGRATION_RECOVERING",
                             "Session " + session_id + ": legacy v4 generation " + v4_log.filename().string() +
                                 " backed up; migrating from historical generation v" +
                                 std::to_string(lower->version) + " (" + lower->path.filename().string() + ")");
        }
      }
    }

    // 单遍流式校验并可选转发给调用方 on_event（如 attachForWrite 边扫边瘦身）；
    // 仅在尾部断帧抢救时才回退 readSession 完成磁盘重写，不重复回调 on_event。
    auto meta = scanSession(v4_log, on_event);
    if (!meta) return meta.error();
    if (out_inherited_event_count) {
      *out_inherited_event_count = meta.value().inherited_event_count;
    }

    const std::string fname = utf::wideToUtf8(v4_log.filename().wstring());
    LogCompression comp = LogCompression::Zstd;
    (void)parseGenerationLogFilename(fname, comp);

    if (!meta.value().had_torn_tail) {
      SessionWriteHandle handle;
      handle.header_ = std::move(meta.value().header);
      handle.log_path_ = stripNativeLongPathPrefix(v4_log);
      handle.compression_ = comp;
      handle.lease_ = std::move(lease.value());
      handle.next_seq_ = static_cast<SessionSeq>(meta.value().event_count);
      handle.shared_ = shared_;
      handle.claim_ = claim;
      DSH_LOG_DEBUG("compat", "Opened session for write id=" + handle.header_.id +
                                  " next_seq=" + std::to_string(handle.next_seq_));
      return handle;
    }

    auto loaded = readSession(v4_log);
    if (!loaded) return loaded.error();

    SessionWriteHandle handle;
    handle.header_ = std::move(loaded.value().header);
    handle.log_path_ = stripNativeLongPathPrefix(v4_log);
    handle.compression_ = comp;
    handle.lease_ = std::move(lease.value());
    handle.shared_ = shared_;
    handle.claim_ = claim;

    DSH_LOG_WARN("compat", "Truncating torn session tail to committed_bytes=" +
                               std::to_string(loaded.value().committed_bytes) +
                               " id=" + handle.header_.id);
    auto tr = truncateFileTo(v4_log, loaded.value().committed_bytes);
    if (!tr) return tr.error();
    {
      std::scoped_lock lk(memo_mu_);
      cold_memo_.clear();
    }
    // 截断至最后一个完整校验帧后，将残帧内已抢救出的完整行重压为合法 Zstd 帧落盘，保证磁盘与内存 seq 严格连续
    handle.next_seq_ = static_cast<SessionSeq>(loaded.value().committed_event_count);
    if (loaded.value().events.size() > loaded.value().committed_event_count) {
      std::vector<SessionEvent> salvaged(
          loaded.value().events.begin() +
              static_cast<std::ptrdiff_t>(loaded.value().committed_event_count),
          loaded.value().events.end());
      auto reapp = handle.appendEvents(salvaged);
      if (!reapp) return reapp.error();
    }
    shared_->notifier.notify(handle.header_.id);

    DSH_LOG_DEBUG("compat", "Opened session for write id=" + handle.header_.id +
                                " next_seq=" + std::to_string(handle.next_seq_));
    return handle;
  };

  // 迁移标记摘要核对：未追加时 marker.v4Sha256 应与当前文件一致；不一致说明迁移后已有追加（仍以现有 v4 为准）。
  auto marker_matches_current = [&](const MigrationMarker& marker) -> bool {
    const auto actual = sha256FileHex(marker.v4_path);
    if (!actual.has_value()) return false;
    return marker.v4_sha256.has_value() && *actual == *marker.v4_sha256;
  };

  if (source_version >= kSessionFormatVersion) {
    // v4 直接打开：marker 指向这份 v4 才视为已标记。
    const auto marker = findMigrationMarker(dir, log_path.filename().string());
    const bool marked = marker.has_value() && marker->v4_file == log_path.filename().string();
    if (marked) {
      DSH_LOG_DEBUG("compat", "Migration marker for id=" + session_id +
                                  (marker_matches_current(*marker) ? " verified (unmodified v4)"
                                                                  : " verified (v4 has appends after migration)"));
    }
    auto opened = open_v4(log_path, marked);
    if (!recovery_source.has_value()) return opened;
  }

  // ---------------- 旧格式（v0–v3）迁移发布 ----------------
  // R2-1：旧 generation 路径同样先看迁移标记。迁移成功后 v4 可能已被继续追加（标题/新消息），
  // 绝不能从旧源重迁覆盖：标记指向的 v4 才是现行文件，直接走现有 v4 验证打开，并让调用方从 handle.logPath() 拿到新路径。
  if (const auto marker = findMigrationMarker(dir, canonical_v4_name); marker.has_value()) {
    DSH_LOG_DEBUG("compat", "Migration marker for id=" + session_id +
                                (marker_matches_current(*marker) ? " verified (unmodified v4)"
                                                                : " verified (v4 has appends after migration)"));
    return open_v4(marker->v4_path, true);
  }

  // 无有效迁移标记：读旧源完整迁移 → 再与目录中已有 v4 对比。无标记的已有 v4 绝不自动覆盖。
  const auto old_log = recovery_source.value_or(log_path);
  int migration_source_version = source_version;
  if (recovery_source.has_value()) {
    auto old_head = readHeader(old_log);
    if (old_head) migration_source_version = old_head.value().header.version;
  }
  const std::string fname = utf::wideToUtf8(old_log.filename().wstring());
  LogCompression src_comp = LogCompression::Zstd;
  if (!parseGenerationLogFilename(fname, src_comp).has_value()) {
    return Error::make(ErrorDomain::Format, "INVALID_LOG_FILENAME", "Non-canonical session log filename: " + fname);
  }
  auto phys = readPhysicalLogForMigration(toNativeLongPath(old_log), src_comp);
  if (!phys) return phys.error();
  // v3→v4 的 catalog 补齐要读外部子会话证据：从同一 sessions 根收集当前会话的直属 subagent 子会话
  std::vector<nlohmann::json> children;
  if (phys.value().header.is_object() && phys.value().header.contains("id") && phys.value().header["id"].is_string()) {
    children = collectHistoricalChildFacts(*this, phys.value().header["id"].get<std::string>());
  }
  auto migrated = migrateSessionToV4(phys.value().header, phys.value().rows, children);
  if (!migrated) return migrated.error();

  const auto v4_path = dir / canonical_v4_name;
  const std::string hline = serializeHeader(migrated.value().header).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
  std::string payload;
  if (compression_ == LogCompression::Zstd) {
    auto f0 = compressZstdFrame(hline);
    if (!f0) return f0.error();
    payload = std::move(f0.value());
    if (!migrated.value().events.empty()) {
      std::string ev_lines;
      ev_lines.reserve(migrated.value().events.size() * 128u);
      for (const auto& ev : migrated.value().events) {
        ev_lines.append(serializeEvent(ev).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        ev_lines.push_back('\n');
      }
      auto f1 = compressZstdFrame(ev_lines);
      if (!f1) return f1.error();
      payload.append(f1.value());
    }
  } else {
    payload = hline;
    for (const auto& ev : migrated.value().events) {
      payload.append(serializeEvent(ev).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
      payload.push_back('\n');
    }
  }

  // 已有 v4：字节一致 → 视为同一份已落盘的迁移产物（可能仅 marker 写出失败），只补写标记；
  // 字节不同 → 显式冲突返回，不写任何字节、不自动备份或替换（避免覆盖迁移后追加的数据或伪 v4 现场）。
  std::error_code exists_ec;
  const auto native_v4 = toNativeLongPath(v4_path);
  if (std::filesystem::exists(native_v4, exists_ec) && !exists_ec) {
    auto existing = readAllBytes(v4_path);
    if (!existing) return existing.error();
    const std::string existing_text(reinterpret_cast<const char*>(existing.value().data()), existing.value().size());
    if (existing_text != payload) {
      // 现存 v4 残留旧语义（旧 DSH-N 伪 v4）时先备份再重迁；正常 v4 仍按冲突处理，不静默覆盖。
      if (recovery_source.has_value() || has_legacy_v4_semantics(v4_path)) {
        if (!recovery_source.has_value()) {
          auto bk = backupLegacyV4(v4_path);
          if (!bk) return bk.error();
        }
        auto wr = writeFileAtomic(v4_path, payload, false);
        if (!wr) return wr.error();
      } else {
        const std::string existing_hash = crypto::sha256Hex(existing_text);
        const std::string migrated_hash = crypto::sha256Hex(payload);
        DSH_LOG_WARN("compat", "Migration conflict id=" + migrated.value().header.id + " v4=" + canonical_v4_name +
                                   " existing_sha256=" + existing_hash + " migrated_sha256=" + migrated_hash);
        return Error::make(ErrorDomain::Format, "SESSION_MIGRATION_CONFLICT",
                           "Session " + migrated.value().header.id + " migration conflict: existing " + canonical_v4_name +
                               " has no migration marker and differs from the migration product of " + fname +
                               " (existing sha256=" + existing_hash.substr(0, 16) + ", migrated sha256=" +
                               migrated_hash.substr(0, 16) + "); refusing to overwrite existing v4");
      }
    }
  } else {
    auto wr = writeFileAtomic(v4_path, payload, false);
    if (!wr) return wr.error();
  }

  // 一次性迁移标记：证明这份 v4 是本存储从旧 generation 迁移发布的产物。
  // 之后即便目录里仍留着旧 generation，打开 v4 或旧 generation 路径都直接信任它，不再重迁或探测。
  {
    const auto marker_path = v4_path.parent_path() / (v4_path.filename().string() + ".migrated.json");
    const nlohmann::json marker = {{"v4File", v4_path.filename().string()},
                                   {"v4Sha256", crypto::sha256Hex(payload)},
                                   {"sourceVersion", migration_source_version}};
    auto mres = writeFileAtomic(marker_path, marker.dump(), false);
    if (!mres) {
      DSH_LOG_WARN("compat", "Failed to write migration marker for " + v4_path.filename().string() +
                                 ": " + mres.error().message);
    }
  }

  if (on_event) {
    for (const auto& ev : migrated.value().events) {
      SessionEvent copy = ev;
      if (!on_event(std::move(copy))) break;
    }
  }
  if (out_inherited_event_count) *out_inherited_event_count = migrated.value().inherited_event_count;
  {
    std::scoped_lock lk(memo_mu_);
    cold_memo_.clear();
  }
  SessionWriteHandle handle;
  handle.header_ = std::move(migrated.value().header);
  handle.log_path_ = v4_path;
  handle.compression_ = compression_;
  handle.lease_ = std::move(lease.value());
  handle.next_seq_ = static_cast<SessionSeq>(migrated.value().events.size());
  handle.shared_ = shared_;
  handle.claim_ = claim;
  shared_->notifier.notify(handle.header_.id);
  DSH_LOG_INFO("compat", "Migrated session v" + std::to_string(migration_source_version) + " -> v4 id=" + handle.header_.id +
                             " events=" + std::to_string(handle.next_seq_));
  return handle;
}

}  // namespace dsh::compat
