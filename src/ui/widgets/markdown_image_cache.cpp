#include "ui/widgets/markdown_image_cache.h"

#include "base/utf.h"
#include "net/http_transport.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

namespace dsh::ui {

namespace {

std::wstring hashUrlHex(std::wstring_view url) {
  uint64_t h = 14695981039346656037ULL;
  for (wchar_t ch : url) {
    h ^= static_cast<uint64_t>(ch);
    h *= 1099511628211ULL;
  }
  wchar_t buf[24]{};
  std::swprintf(buf, 24, L"%016llx", static_cast<unsigned long long>(h));
  return buf;
}

std::wstring resolveLocalImagePath(std::wstring_view url, std::wstring_view workspace_root) {
  std::wstring path(url);
  if (path.starts_with(L"file:///")) {
    path = path.substr(8);
#ifdef _WIN32
    std::replace(path.begin(), path.end(), L'/', L'\\');
#endif
  } else if (path.starts_with(L"file://")) {
    path = path.substr(7);
  }
  std::error_code ec;
  std::filesystem::path p(path);
  if (p.is_relative() && !workspace_root.empty() && !workspace_root.starts_with(L"ssh://")) {
    p = std::filesystem::path(workspace_root) / p;
  }
  if (std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec)) {
    return p.wstring();
  }
  return {};
}

bool readFileBounded(const std::filesystem::path& p, size_t max_bytes, std::string& out) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(p, ec);
  if (ec || sz == 0 || sz > max_bytes) return false;
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs) return false;
  out.resize(static_cast<size_t>(sz));
  ifs.read(out.data(), static_cast<std::streamsize>(sz));
  return ifs.good() || static_cast<size_t>(ifs.gcount()) == static_cast<size_t>(sz);
}

bool writeFileAtomic(const std::filesystem::path& dst, const std::string& data) {
  std::error_code ec;
  std::filesystem::create_directories(dst.parent_path(), ec);
  const auto tmp = dst.wstring() + L".tmp";
  {
    std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    ofs.flush();
    if (!ofs) {
      std::filesystem::remove(std::filesystem::path(tmp), ec);
      return false;
    }
  }
  std::filesystem::rename(std::filesystem::path(tmp), dst, ec);
  if (ec) {
    std::filesystem::remove(dst, ec);
    ec.clear();
    std::filesystem::rename(std::filesystem::path(tmp), dst, ec);
    if (ec) {
      std::filesystem::remove(std::filesystem::path(tmp), ec);
      return false;
    }
  }
  return true;
}

}  // namespace

MarkdownImageCache::MarkdownImageCache() : worker_(&MarkdownImageCache::workerLoop, this) {}

MarkdownImageCache::~MarkdownImageCache() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    stopping_ = true;
    queue_.clear();
  }
  stop_src_.request_stop();
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  std::error_code ec;
  for (auto& [k, e] : entries_) {
    if (e.is_temp_file && !e.local_path.empty()) {
      std::filesystem::remove(std::filesystem::path(e.local_path), ec);
    }
  }
}

void MarkdownImageCache::evictIfNeededLocked(el::ImageStore* store) {
  while (entries_.size() > kMaxEntries) {
    auto victim = entries_.end();
    uint64_t oldest = std::numeric_limits<uint64_t>::max();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->second.state == Entry::State::Pending) continue;
      if (it->second.last_use_seq < oldest) {
        oldest = it->second.last_use_seq;
        victim = it;
      }
    }
    if (victim == entries_.end()) break;
    if (store && victim->second.handle.valid()) {
      store->release(victim->second.handle);
    }
    if (victim->second.is_temp_file && !victim->second.local_path.empty()) {
      std::error_code ec;
      std::filesystem::remove(std::filesystem::path(victim->second.local_path), ec);
    }
    entries_.erase(victim);
  }
}

el::ImageHandle MarkdownImageCache::resolve(std::wstring_view url,
                                            std::wstring_view workspace_root,
                                            std::wstring* local_path_out) {
  if (url.empty()) return {};
  const bool is_http = url.starts_with(L"http://") || url.starts_with(L"https://");
  std::wstring resolved_local;
  std::wstring key;
  if (is_http) {
    key.assign(url);
  } else {
    resolved_local = resolveLocalImagePath(url, workspace_root);
    if (resolved_local.empty()) return {};
    key = L"local:" + resolved_local;
  }

  auto* store = el::imagesOrNull();
  std::lock_guard<std::mutex> lk(mu_);
  if (store != bound_store_) {
    // 窗口重建导致 ImageStore 实例切换时，清空旧纹理缓存让后续按需重新加载
    std::error_code ec;
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->second.state == Entry::State::Pending) {
        ++it;
        continue;
      }
      if (it->second.is_temp_file && !it->second.local_path.empty()) {
        std::filesystem::remove(std::filesystem::path(it->second.local_path), ec);
      }
      it = entries_.erase(it);
    }
    bound_store_ = store;
  }

  auto it = entries_.find(key);
  if (it != entries_.end()) {
    Entry& e = it->second;
    e.last_use_seq = ++use_seq_;
    if (local_path_out && !e.local_path.empty()) {
      *local_path_out = e.local_path;
    }
    if (e.state == Entry::State::Ready) {
      return e.handle;
    }
    if (e.state == Entry::State::BytesReady && store) {
      if (!e.raw_bytes.empty()) {
        e.handle = store->create(e.raw_bytes.data(), e.raw_bytes.size());
      }
      // 解码完成后立即释放原始字节；解码失败直接置为 Failed，绝不每帧死循环重试
      std::string().swap(e.raw_bytes);
      e.state = e.handle.valid() ? Entry::State::Ready : Entry::State::Failed;
      if (e.state == Entry::State::Ready) {
        version_.fetch_add(1, std::memory_order_release);
      }
      return e.handle;
    }
    return {};
  }

  Entry entry;
  entry.state = Entry::State::Pending;
  entry.local_path = resolved_local;
  entry.last_use_seq = ++use_seq_;
  entries_.emplace(key, std::move(entry));
  evictIfNeededLocked(store);

  if (local_path_out && !resolved_local.empty()) {
    *local_path_out = resolved_local;
  }

  queue_.push_back(Job{
      .key = std::move(key),
      .resolved_local = std::move(resolved_local),
      .is_http = is_http,
      .post_tok = el::currentWindowPostToken(),
  });
  cv_.notify_one();
  return {};
}

void MarkdownImageCache::workerLoop() {
  auto transport = dsh::net::createDefaultHttpTransport();
  while (true) {
    Job job;
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait(lk, [this]() { return stopping_ || !queue_.empty(); });
      if (stopping_) break;
      job = std::move(queue_.front());
      queue_.pop_front();
    }

    std::string bytes;
    std::wstring cache_file = job.resolved_local;
    bool is_temp = false;
    bool ok = false;

    if (job.is_http) {
      dsh::net::HttpRequest req;
      req.method = "GET";
      req.url = utf::wideToUtf8(job.key);
      req.allow_redirects = true;
      req.max_redirects = 5;
      req.connect_timeout_ms = 8000;
      req.idle_timeout_ms = 12000;
      req.headers.emplace_back("User-Agent", dsh::net::defaultUserAgent());
      auto res = transport->sendBuffered(req, stop_src_.get_token(), kMaxImageBytes);
      if (res && res->first.status_code >= 200 && res->first.status_code < 300 && !res->second.empty()) {
        bytes = std::move(res->second);
        std::error_code ec;
        const auto dst = std::filesystem::temp_directory_path(ec) / L"dsh_md_img_cache" /
                         (hashUrlHex(job.key) + L".img");
        if (!ec && writeFileAtomic(dst, bytes)) {
          cache_file = dst.wstring();
          is_temp = true;
        }
        ok = true;
      }
    } else if (!job.resolved_local.empty()) {
      ok = readFileBounded(std::filesystem::path(job.resolved_local), kMaxImageBytes, bytes);
    }

    {
      std::lock_guard<std::mutex> lk(mu_);
      if (stopping_) break;
      auto it = entries_.find(job.key);
      if (it != entries_.end()) {
        if (ok) {
          it->second.state = Entry::State::BytesReady;
          it->second.raw_bytes = std::move(bytes);
          it->second.local_path = std::move(cache_file);
          it->second.is_temp_file = is_temp;
          version_.fetch_add(1, std::memory_order_release);
        } else {
          it->second.state = Entry::State::Failed;
        }
      }
    }

    if (ok && job.post_tok.valid()) {
      el::postToWindow(job.post_tok, []() {}, el::PostScope::Recompose);
    }
  }
}

}  // namespace dsh::ui
