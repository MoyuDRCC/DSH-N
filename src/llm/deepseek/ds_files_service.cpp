#include "llm/deepseek/ds_files_service.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "compat/locks.h"
#include "compat/paths.h"
#include "compat/storage_json.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <thread>
#include <unordered_set>

namespace dsh::llm {

namespace {

constexpr std::string_view kFilesBetaHeader = "files-api-2025-04-14";
constexpr std::string_view kOwnedPrefix = "dsh-";

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool isQuotaErrorText(std::string_view detail) noexcept {
  const std::string lower = toLowerAscii(detail);
  return lower.find("quota") != std::string::npos ||
         lower.find("storage") != std::string::npos ||
         lower.find("stored files") != std::string::npos ||
         lower.find("file count") != std::string::npos ||
         lower.find("too many files") != std::string::npos;
}

std::string extensionForMediaType(std::string_view mime) {
  if (mime == "image/png") return "png";
  if (mime == "image/webp") return "webp";
  if (mime == "image/gif") return "gif";
  return "jpeg";
}

std::string buildOwnedFilename(const NormalizedImageVariant& v) {
  const std::string att = bareSha256Hex(v.attachment_id);
  const std::string var = bareSha256Hex(v.variant_id);
  const std::string att16 = att.substr(0, std::min<size_t>(16, att.size()));
  const std::string var8 = var.substr(0, std::min<size_t>(8, var.size()));
  return std::string(kOwnedPrefix) + att16 + "-" + var8 + "." + extensionForMediaType(v.media_type);
}

std::string urlEncodePathSegment(std::string_view raw) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

bool isReusable(const DeepSeekUploadRecord& r, int64_t now_ms, int64_t margin_ms) noexcept {
  return (r.expires_at_ms - now_ms) > margin_ms;
}

}  // namespace

std::string resolveMessagesApiRoot(std::string_view base_url) {
  std::string s(base_url);
  while (!s.empty() && s.back() == '/') s.pop_back();
  if (s.ends_with("/messages")) {
    s.erase(s.size() - 9);
  }
  if (!s.ends_with("/v1")) {
    s += "/v1";
  }
  return s;
}

std::string computeDeepSeekFileScope(
    std::string_view base_url,
    const std::vector<std::pair<std::string, std::string>>& auth_headers) {
  const std::string api_root = resolveMessagesApiRoot(base_url);
  // 对齐原版 llm-deepseek：files-v3.json scope 仅对凭据头求哈希，排除 x-client-* 客户端元数据头以保证跨版本与原版共享复用
  std::vector<std::pair<std::string, std::string>> sorted;
  sorted.reserve(auth_headers.size());
  for (const auto& kv : auth_headers) {
    const std::string lk = toLowerAscii(kv.first);
    if (lk.starts_with("x-client-")) continue;
    sorted.push_back(kv);
  }
  std::sort(sorted.begin(), sorted.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  nlohmann::json pairs = nlohmann::json::array();
  for (const auto& [k, v] : sorted) {
    pairs.push_back(nlohmann::json::array({k, v}));
  }
  crypto::Sha256 sha;
  sha.update(api_root);
  const uint8_t nul = 0;
  sha.update(std::span<const uint8_t>(&nul, 1));
  sha.update(pairs.dump());
  return crypto::toHexLower(sha.finalize());
}

bool isDeepSeekStaleFileIdError(std::string_view error_detail) noexcept {
  const std::string lower = toLowerAscii(error_detail);
  if (lower.find("file") == std::string::npos) return false;
  return lower.find("expired") != std::string::npos ||
         lower.find("not_found") != std::string::npos ||
         lower.find("not found") != std::string::npos ||
         lower.find("deleted") != std::string::npos ||
         lower.find("does not exist") != std::string::npos ||
         lower.find("do not exist") != std::string::npos ||
         lower.find("not created under") != std::string::npos ||
         lower.find("invalid") != std::string::npos;
}

DsFilesService::DsFilesService(std::filesystem::path dsh_home,
                               std::shared_ptr<net::IHttpTransport> transport)
    : index_path_(std::move(dsh_home) / "llm-deepseek" / "files-v3.json"),
      transport_(std::move(transport)) {}

DsFilesService::~DsFilesService() {
  // 通知所有后台上传线程中止并等待全部退出，避免析构后悬空访问 this
  shutdown_stop_.request_stop();
  std::unique_lock lk(workers_mu_);
  workers_cv_.wait(lk, [this] { return active_workers_ == 0; });
}

std::vector<DeepSeekUploadRecord> DsFilesService::loadIndexUnlocked() const {
  std::vector<DeepSeekUploadRecord> out;
  std::ifstream in(compat::toNativeLongPath(index_path_), std::ios::binary);
  if (!in) return out;
  try {
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto j = nlohmann::json::parse(raw);
    if (!j.is_object() || j.value("formatVersion", 0) != 3 || !j.contains("records") ||
        !j["records"].is_array()) {
      return out;
    }
    std::unordered_set<std::string> seen;
    for (const auto& item : j["records"]) {
      if (!item.is_object()) continue;
      DeepSeekUploadRecord rec;
      rec.scope = item.value("scope", std::string{});
      rec.attachment_id = item.value("attachmentId", std::string{});
      rec.variant_id = item.value("variantId", std::string{});
      rec.file_id = item.value("fileId", std::string{});
      rec.bytes = item.value("bytes", int64_t{-1});
      rec.created_at_ms = item.value("createdAt", int64_t{-1});
      rec.expires_at_ms = item.value("expiresAt", int64_t{-1});
      if (rec.scope.size() != 64 || !rec.attachment_id.starts_with("sha256:") ||
          !rec.variant_id.starts_with("sha256:") || rec.file_id.empty() ||
          rec.bytes < 0 || rec.created_at_ms < 0 || rec.expires_at_ms < 0) {
        continue;
      }
      const std::string key = rec.scope + '\0' + rec.variant_id;
      if (seen.insert(key).second) {
        out.push_back(std::move(rec));
      }
    }
  } catch (...) {
    out.clear();
  }
  return out;
}

Result<DeepSeekUploadRecord> DsFilesService::commitRecordLocked(
    const DeepSeekUploadRecord& candidate,
    int64_t now_ms,
    int64_t refresh_margin_ms) {
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(index_path_.parent_path()), ec);
  auto lock = compat::FileLock::acquire(index_path_, 5'000);
  if (!lock) return lock.error();

  auto existing_records = loadIndexUnlocked();
  for (const auto& r : existing_records) {
    if (r.scope == candidate.scope && r.variant_id == candidate.variant_id &&
        isReusable(r, now_ms, refresh_margin_ms)) {
      return r;
    }
  }

  nlohmann::json arr = nlohmann::json::array();
  for (const auto& r : existing_records) {
    if (!isReusable(r, now_ms, refresh_margin_ms)) continue;
    if (r.scope == candidate.scope && r.variant_id == candidate.variant_id) continue;
    arr.push_back({
        {"scope", r.scope},
        {"attachmentId", r.attachment_id},
        {"variantId", r.variant_id},
        {"fileId", r.file_id},
        {"bytes", r.bytes},
        {"createdAt", r.created_at_ms},
        {"expiresAt", r.expires_at_ms},
    });
  }
  arr.push_back({
      {"scope", candidate.scope},
      {"attachmentId", candidate.attachment_id},
      {"variantId", candidate.variant_id},
      {"fileId", candidate.file_id},
      {"bytes", candidate.bytes},
      {"createdAt", candidate.created_at_ms},
      {"expiresAt", candidate.expires_at_ms},
  });

  const nlohmann::json doc = {{"formatVersion", 3}, {"records", std::move(arr)}};
  auto wr = compat::writeFileAtomic(index_path_, doc.dump(2) + "\n", true);
  if (!wr) return wr.error();
  return candidate;
}

void DsFilesService::invalidateMappings(
    std::string_view base_url,
    const std::vector<std::pair<std::string, std::string>>& auth_headers,
    const std::vector<std::pair<std::string, std::string>>& variant_and_file_ids) {
  if (variant_and_file_ids.empty()) return;
  const std::string scope = computeDeepSeekFileScope(base_url, auth_headers);
  std::unordered_set<std::string> targets;
  for (const auto& [vid, fid] : variant_and_file_ids) {
    targets.insert(vid + '\0' + fid);
  }

  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(index_path_.parent_path()), ec);
  auto lock = compat::FileLock::acquire(index_path_, 3'000);
  if (!lock) return;

  const auto current = loadIndexUnlocked();
  nlohmann::json kept = nlohmann::json::array();
  bool removed_any = false;
  for (const auto& r : current) {
    if (r.scope == scope && targets.contains(r.variant_id + '\0' + r.file_id)) {
      removed_any = true;
      continue;
    }
    kept.push_back({
        {"scope", r.scope},
        {"attachmentId", r.attachment_id},
        {"variantId", r.variant_id},
        {"fileId", r.file_id},
        {"bytes", r.bytes},
        {"createdAt", r.created_at_ms},
        {"expiresAt", r.expires_at_ms},
    });
  }
  if (removed_any) {
    const nlohmann::json doc = {{"formatVersion", 3}, {"records", std::move(kept)}};
    (void)compat::writeFileAtomic(index_path_, doc.dump(2) + "\n", true);
  }
}

Result<DeepSeekUploadRecord> DsFilesService::ensureUploaded(
    const NormalizedImageVariant& variant,
    std::string_view base_url,
    const std::vector<std::pair<std::string, std::string>>& auth_headers,
    std::stop_token stop,
    const DeepSeekFilePolicy& policy) {
  if (!transport_) {
    return Error::make(ErrorDomain::Network, "NO_TRANSPORT", "HTTP transport unavailable for Files API");
  }
  const std::string api_root = resolveMessagesApiRoot(base_url);
  const std::string scope = computeDeepSeekFileScope(base_url, auth_headers);
  const int64_t now_ms = nowEpochMs();

  for (const auto& r : loadIndexUnlocked()) {
    if (r.scope == scope && r.variant_id == variant.variant_id &&
        isReusable(r, now_ms, policy.refresh_margin_ms)) {
      return r;
    }
  }

  const std::string flight_key = scope + '\0' + variant.variant_id;
  std::shared_future<Result<DeepSeekUploadRecord>> shared_fut;
  auto owner_promise = std::make_shared<std::promise<Result<DeepSeekUploadRecord>>>();
  bool is_leader = false;

  {
    std::scoped_lock lk(inflight_mu_);
    auto it = inflight_.find(flight_key);
    if (it != inflight_.end()) {
      shared_fut = it->second;
    } else {
      shared_fut = owner_promise->get_future().share();
      inflight_.emplace(flight_key, shared_fut);
      is_leader = true;
    }
  }

  if (is_leader) {
    // 领头上传放到后台线程执行，领头与跟随者统一按 50ms 切片检查 stop_token，点击停止即时返回
    {
      std::scoped_lock lk(workers_mu_);
      ++active_workers_;
    }
    auto shutdown_token = shutdown_stop_.get_token();
    std::thread([this, prom = std::move(owner_promise), flight_key, variant, api_root, scope,
                 auth_headers, policy, shutdown_token]() mutable {
      struct WorkerGuard {
        DsFilesService* self;
        ~WorkerGuard() {
          std::scoped_lock lk(self->workers_mu_);
          --self->active_workers_;
          self->workers_cv_.notify_all();
        }
      } guard{this};
      Result<DeepSeekUploadRecord> outcome =
          performUploadWithQuotaRecovery(variant, api_root, scope, auth_headers, policy, shutdown_token);
      {
        std::scoped_lock lk(inflight_mu_);
        inflight_.erase(flight_key);
      }
      prom->set_value(std::move(outcome));
    }).detach();
  }

  while (shared_fut.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "ABORTED", "DeepSeek file upload wait cancelled");
    }
  }
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "ABORTED", "DeepSeek file upload cancelled");
  }
  return shared_fut.get();
}

Result<DeepSeekUploadRecord> DsFilesService::performUploadWithQuotaRecovery(
    const NormalizedImageVariant& variant,
    const std::string& api_root,
    const std::string& scope,
    const std::vector<std::pair<std::string, std::string>>& auth_headers,
    const DeepSeekFilePolicy& policy,
    std::stop_token stop) {
  auto res = uploadOnceHttp(variant, api_root, scope, auth_headers, policy, stop);
  if (!res && isQuotaErrorText(res.error().message) && !stop.stop_requested()) {
    int reclaimed = 0;
    {
      std::scoped_lock lk(quota_mu_);
      reclaimed = reclaimOldestOwnedFiles(api_root, auth_headers, policy.quota_cleanup_batch, stop);
    }
    if (reclaimed > 0 && !stop.stop_requested()) {
      res = uploadOnceHttp(variant, api_root, scope, auth_headers, policy, stop);
    }
  }
  if (!res) return res.error();

  const DeepSeekUploadRecord candidate = res.value();
  auto committed = commitRecordLocked(candidate, nowEpochMs(), policy.refresh_margin_ms);
  if (!committed) return candidate;
  if (committed.value().file_id != candidate.file_id) {
    deleteRemoteFileBestEffort(api_root, auth_headers, candidate.file_id, stop);
  }
  return committed.value();
}

Result<DeepSeekUploadRecord> DsFilesService::uploadOnceHttp(
    const NormalizedImageVariant& variant,
    const std::string& api_root,
    const std::string& scope,
    const std::vector<std::pair<std::string, std::string>>& auth_headers,
    const DeepSeekFilePolicy& policy,
    std::stop_token stop) {
  const std::string boundary = "----dsh-" + crypto::randomUuidV4();
  const std::string fname = buildOwnedFilename(variant);

  std::string body;
  body.reserve(variant.bytes.size() + 512);
  body.append("--").append(boundary).append("\r\n");
  body.append("Content-Disposition: form-data; name=\"expires_after[anchor]\"\r\n\r\ncreated_at\r\n");
  body.append("--").append(boundary).append("\r\n");
  body.append("Content-Disposition: form-data; name=\"expires_after[seconds]\"\r\n\r\n");
  body.append(std::to_string(policy.expires_after_seconds)).append("\r\n");
  body.append("--").append(boundary).append("\r\n");
  body.append("Content-Disposition: form-data; name=\"file\"; filename=\"").append(fname).append("\"\r\n");
  body.append("Content-Type: ").append(variant.media_type).append("\r\n\r\n");
  body.append(reinterpret_cast<const char*>(variant.bytes.data()), variant.bytes.size());
  body.append("\r\n--").append(boundary).append("--\r\n");

  net::HttpRequest req;
  req.method = "POST";
  req.url = api_root + "/files";
  req.body = std::move(body);
  req.idle_timeout_ms = policy.upload_timeout_ms;
  req.allow_redirects = false;
  req.headers.emplace_back("Content-Type", "multipart/form-data; boundary=" + boundary);
  req.headers.emplace_back("Accept", "application/json");
  req.headers.emplace_back("anthropic-version", "2023-06-01");
  req.headers.emplace_back("anthropic-beta", std::string(kFilesBetaHeader));
  for (const auto& [hk, hv] : auth_headers) {
    req.headers.emplace_back(hk, hv);
  }

  auto resp = transport_->sendBuffered(req, stop);
  if (!resp) return resp.error();
  const int status = resp.value().first.status_code;
  const std::string& resp_body = resp.value().second;
  if (status < 200 || status >= 300) {
    return Error::make(ErrorDomain::Llm, "FILES_API_HTTP_" + std::to_string(status),
                       "DeepSeek Files API upload failed (HTTP " + std::to_string(status) +
                           "): " + resp_body.substr(0, 400));
  }

  try {
    auto j = nlohmann::json::parse(resp_body);
    if (!j.is_object() || j.value("type", std::string{}) != "file") {
      return Error::make(ErrorDomain::Llm, "INVALID_RESPONSE", "Files API returned non-file object");
    }
    const std::string fid = j.value("id", std::string{});
    const int64_t size_bytes = j.value("size_bytes", int64_t{-1});
    const std::string created_iso = j.value("created_at", std::string{});
    const int64_t created_ms = created_iso.empty() ? nowEpochMs() : compat::parseIso8601UtcMs(created_iso);
    if (fid.empty() || size_bytes != static_cast<int64_t>(variant.bytes.size()) || created_ms <= 0) {
      return Error::make(ErrorDomain::Llm, "INVALID_RESPONSE",
                         "Files API upload metadata mismatch");
    }

    DeepSeekUploadRecord rec;
    rec.scope = scope;
    rec.attachment_id = variant.attachment_id;
    rec.variant_id = variant.variant_id;
    rec.file_id = fid;
    rec.bytes = size_bytes;
    rec.created_at_ms = (created_ms / 1000) * 1000;
    rec.expires_at_ms = rec.created_at_ms + policy.expires_after_seconds * 1000;
    return rec;
  } catch (const std::exception& ex) {
    return Error::make(ErrorDomain::Llm, "INVALID_RESPONSE",
                       std::string("Failed to parse Files API upload JSON: ") + ex.what());
  }
}

int DsFilesService::reclaimOldestOwnedFiles(
    const std::string& api_root,
    const std::vector<std::pair<std::string, std::string>>& auth_headers,
    int max_delete,
    std::stop_token stop) {
  if (max_delete <= 0) return 0;

  struct OwnedEntry {
    std::string id;
    int64_t created_ms = 0;
  };
  std::vector<OwnedEntry> candidates;
  std::string after_id;

  for (int page_idx = 0; page_idx < 12 && !stop.stop_requested(); ++page_idx) {
    net::HttpRequest req;
    req.method = "GET";
    req.url = api_root + "/files?limit=1000";
    if (!after_id.empty()) {
      req.url += "&after_id=" + urlEncodePathSegment(after_id);
    }
    req.idle_timeout_ms = 15'000;
    req.allow_redirects = false;
    req.headers.emplace_back("Accept", "application/json");
    req.headers.emplace_back("anthropic-version", "2023-06-01");
    req.headers.emplace_back("anthropic-beta", std::string(kFilesBetaHeader));
    for (const auto& [hk, hv] : auth_headers) {
      req.headers.emplace_back(hk, hv);
    }

    auto resp = transport_->sendBuffered(req, stop);
    if (!resp || resp.value().first.status_code < 200 || resp.value().first.status_code >= 300) break;

    try {
      auto j = nlohmann::json::parse(resp.value().second);
      if (!j.is_object() || !j.contains("data") || !j["data"].is_array()) break;
      for (const auto& item : j["data"]) {
        if (!item.is_object()) continue;
        const std::string fname = item.value("filename", std::string{});
        const std::string fid = item.value("id", std::string{});
        if (fid.empty() || !fname.starts_with(kOwnedPrefix)) continue;
        const std::string c_iso = item.value("created_at", std::string{});
        const int64_t cms = c_iso.empty() ? 0 : compat::parseIso8601UtcMs(c_iso);
        candidates.push_back({fid, cms});
      }
      std::sort(candidates.begin(), candidates.end(),
                [](const OwnedEntry& a, const OwnedEntry& b) { return a.created_ms < b.created_ms; });
      if (static_cast<int>(candidates.size()) > max_delete) {
        candidates.resize(static_cast<size_t>(max_delete));
      }
      const bool has_more = j.value("has_more", false);
      const std::string last_id = j.contains("last_id") && j["last_id"].is_string()
                                      ? j["last_id"].get<std::string>()
                                      : std::string{};
      if (!has_more || last_id.empty() || last_id == after_id) break;
      after_id = last_id;
    } catch (...) {
      break;
    }
  }

  int deleted = 0;
  for (const auto& entry : candidates) {
    if (stop.stop_requested()) break;
    net::HttpRequest del_req;
    del_req.method = "DELETE";
    del_req.url = api_root + "/files/" + urlEncodePathSegment(entry.id);
    del_req.idle_timeout_ms = 10'000;
    del_req.allow_redirects = false;
    del_req.headers.emplace_back("Accept", "application/json");
    del_req.headers.emplace_back("anthropic-version", "2023-06-01");
    del_req.headers.emplace_back("anthropic-beta", std::string(kFilesBetaHeader));
    for (const auto& [hk, hv] : auth_headers) {
      del_req.headers.emplace_back(hk, hv);
    }
    auto resp = transport_->sendBuffered(del_req, stop);
    if (resp && resp.value().first.status_code >= 200 && resp.value().first.status_code < 300) {
      ++deleted;
    }
  }
  return deleted;
}

void DsFilesService::deleteRemoteFileBestEffort(
    const std::string& api_root,
    const std::vector<std::pair<std::string, std::string>>& auth_headers,
    std::string_view file_id,
    std::stop_token stop) {
  if (file_id.empty() || !transport_) return;
  net::HttpRequest del_req;
  del_req.method = "DELETE";
  del_req.url = api_root + "/files/" + urlEncodePathSegment(file_id);
  del_req.idle_timeout_ms = 8'000;
  del_req.allow_redirects = false;
  del_req.headers.emplace_back("Accept", "application/json");
  del_req.headers.emplace_back("anthropic-version", "2023-06-01");
  del_req.headers.emplace_back("anthropic-beta", std::string(kFilesBetaHeader));
  for (const auto& [hk, hv] : auth_headers) {
    del_req.headers.emplace_back(hk, hv);
  }
  (void)transport_->sendBuffered(del_req, stop);
}

}  // namespace dsh::llm
