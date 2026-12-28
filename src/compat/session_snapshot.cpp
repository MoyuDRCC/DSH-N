#include "compat/session_store.h"

#include "compat/session_store_internal.h"

#include <nlohmann/json.hpp>

namespace dsh::compat {

using namespace session_store_detail;

std::string SessionStore::persistenceId() const {
  // 与上游对齐：JSON 数组串 [kind, 根绝对路径]，运行时派生标识，不写入任何会话文件。
  const auto abs = std::filesystem::absolute(root_).lexically_normal();
  nlohmann::json id = nlohmann::json::array({"jsonl", utf::wideToUtf8(abs.wstring())});
  return id.dump();
}

Result<std::optional<SessionPersistenceSnapshot>> SessionStore::statSession(
    std::string_view session_id) const {
  if (session_id.empty()) {
    return Error::make(ErrorDomain::Format, "INVALID_SESSION_ID", "Session id cannot be empty");
  }
  auto summary = findSessionById(session_id);
  if (!summary.has_value()) return std::optional<SessionPersistenceSnapshot>(std::nullopt);
  SessionPersistenceSnapshot snap;
  snap.header = summary->header;
  snap.log_path = summary->log_path;
  snap.revision = fileRevisionOpaque(summary->log_path);
  std::error_code ec;
  const auto sz = std::filesystem::file_size(toNativeLongPath(summary->log_path), ec);
  snap.size_bytes = ec ? summary->file_bytes : sz;
  return std::optional<SessionPersistenceSnapshot>(std::move(snap));
}

Result<std::vector<SessionPersistenceSnapshot>> SessionStore::listSessionSnapshots() const {
  auto listed = listSessions();
  if (!listed) return listed.error();
  std::vector<SessionPersistenceSnapshot> out;
  out.reserve(listed.value().size());
  for (const auto& summary : listed.value()) {
    const auto revision = fileRevisionOpaque(summary.log_path);
    if (revision.empty()) continue;  // 列表后被删除/移走，不再出现在快照中
    SessionPersistenceSnapshot snap;
    snap.header = summary.header;
    snap.log_path = summary.log_path;
    snap.revision = revision;
    std::error_code ec;
    const auto sz = std::filesystem::file_size(toNativeLongPath(summary.log_path), ec);
    snap.size_bytes = ec ? summary.file_bytes : sz;
    out.push_back(std::move(snap));
  }
  return out;
}

}  // namespace dsh::compat
