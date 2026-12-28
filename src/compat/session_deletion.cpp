#include "compat/session_store.h"

#include "compat/session_store_internal.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"

#include <algorithm>

namespace dsh::compat {

using namespace session_store_detail;

struct SessionDeletionReservation::Impl {
  enum class State : uint8_t { Active, Deleted };
  SessionStore* store = nullptr;
  std::shared_ptr<SessionStoreSharedState> shared;
  std::string session_id;
  std::shared_ptr<SessionWriteClaim> claim;
  std::vector<std::filesystem::path> dirs;
  std::vector<SessionWriteLease> leases;
  State state = State::Active;
};

SessionDeletionReservation::~SessionDeletionReservation() { release(); }

SessionDeletionReservation::SessionDeletionReservation(SessionDeletionReservation&& other) noexcept
    : impl_(std::move(other.impl_)) {}

SessionDeletionReservation& SessionDeletionReservation::operator=(
    SessionDeletionReservation&& other) noexcept {
  if (this != &other) {
    release();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

void SessionDeletionReservation::release() noexcept {
  if (!impl_) return;
  for (auto& lease : impl_->leases) lease.release();
  impl_->claim.reset();
  impl_.reset();
}

bool SessionDeletionReservation::valid() const noexcept {
  return impl_ && impl_->state == Impl::State::Active;
}

namespace {

// 删除中的目录改名为 <原名>~deleting-<12hex>，表扫描按该后缀跳过并回收残留。
std::wstring makeDeletingName(const std::filesystem::path& dir) {
  std::string hex;
  for (int attempt = 0; attempt < 8; ++attempt) {
    std::string uuid = crypto::randomUuidV4();
    uuid.erase(std::remove(uuid.begin(), uuid.end(), '-'), uuid.end());
    hex = uuid.substr(0, 12);
    const auto candidate = dir.parent_path() / (dir.filename().wstring() + L"~deleting-" + utf::utf8ToWide(hex));
    std::error_code ec;
    if (!std::filesystem::exists(toNativeLongPath(candidate), ec)) break;
  }
  return dir.filename().wstring() + L"~deleting-" + utf::utf8ToWide(hex);
}

}  // namespace

Result<void> SessionDeletionReservation::deleteHistory() {
  if (!impl_ || impl_->state != Impl::State::Active) {
    return Error::make(ErrorDomain::Format, "SESSION_DELETION_RESERVATION_ENDED",
                       "Session deletion reservation is no longer active");
  }
  auto& im = *impl_;
  std::vector<std::filesystem::path> residues;
  residues.reserve(im.dirs.size());
  for (const auto& dir : im.dirs) {
    const auto residue = dir.parent_path() / makeDeletingName(dir);
    std::error_code ec;
    std::filesystem::rename(toNativeLongPath(dir), toNativeLongPath(residue), ec);
    if (ec) {
      return Error::make(ErrorDomain::Io, "SESSION_DELETE_FAILED",
                         "Failed to move session directory for deletion: " + ec.message());
    }
    residues.push_back(residue);
  }

  if (im.store) {
    {
      std::scoped_lock lk(im.store->memo_mu_);
      im.store->cold_memo_.clear();
    }
    im.shared->notifier.notify(im.session_id);
  }
  im.state = Impl::State::Deleted;
  for (auto& lease : im.leases) lease.release();
  im.claim.reset();
  impl_.reset();

  // 目录已原子改名移出会话集合；残留清理失败留给后续目录扫描重试。
  for (const auto& residue : residues) {
    std::error_code ec;
    std::filesystem::remove_all(toNativeLongPath(residue), ec);
    if (ec) DSH_LOG_DEBUG("compat", "Failed cleaning deleting session dir: " + utf::wideToUtf8(residue.wstring()));
  }
  return Result<void>::success();
}

Result<SessionDeletionReservation> SessionStore::reserveDeletion(std::string_view session_id) {
  if (session_id.empty()) {
    return Error::make(ErrorDomain::Format, "INVALID_SESSION_ID", "Session id cannot be empty");
  }
  auto claim = shared_->tryClaim(std::string(session_id), shared_);
  if (!claim) {
    return Error::make(ErrorDomain::LockContention, "SESSION_ALREADY_OWNED",
                       "Session " + std::string(session_id) + " is already owned by this process",
                       /*retryable=*/true);
  }
  const std::string encoded = encodeSegment(session_id);
  std::vector<std::filesystem::path> dirs;
  for (const auto& proj : listProjectDirs()) {
    const auto cand = proj / encoded;
    auto latest = findLatestGenerationInDir(cand);
    if (!latest.has_value()) continue;
    auto hdr = readHeader(latest->path);
    if (hdr && hdr.value().header.id != session_id) {
      return Error::make(ErrorDomain::Format, "SESSION_DELETE_ID_MISMATCH",
                         "Session directory header id does not match requested id: " + std::string(session_id));
    }
    dirs.push_back(cand);
  }
  std::vector<SessionWriteLease> leases;
  leases.reserve(dirs.size());
  for (const auto& dir : dirs) {
    auto lease = SessionWriteLease::tryAcquire(dir);
    if (!lease) {
      return Error::make(ErrorDomain::LockContention, "SESSION_ALREADY_OWNED",
                         "Session " + std::string(session_id) + " is locked by another process",
                         /*retryable=*/false);
    }
    leases.push_back(std::move(lease.value()));
  }
  SessionDeletionReservation reservation;
  reservation.impl_ = std::make_unique<SessionDeletionReservation::Impl>();
  reservation.impl_->store = this;
  reservation.impl_->shared = shared_;
  reservation.impl_->session_id = std::string(session_id);
  reservation.impl_->claim = std::move(claim);
  reservation.impl_->dirs = std::move(dirs);
  reservation.impl_->leases = std::move(leases);
  return reservation;
}

}  // namespace dsh::compat
