#pragma once

#include "el/core/composer.h"
#include "el/gfx/image.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace dsh::ui {

// 有界、可优雅取消的 Markdown 图片异步加载与 GPU 纹理缓存服务（由 AppController 持有生命周期）
class MarkdownImageCache {
 public:
  MarkdownImageCache();
  ~MarkdownImageCache();

  MarkdownImageCache(const MarkdownImageCache&) = delete;
  MarkdownImageCache& operator=(const MarkdownImageCache&) = delete;

  // 解析本地或 HTTP(S) 图片，返回已就绪的 ImageHandle（未就绪时排入后台队列并异步触发重组）
  el::ImageHandle resolve(std::wstring_view url,
                          std::wstring_view workspace_root,
                          std::wstring* local_path_out = nullptr);

  // 每次有新图片下载或就绪时递增，用于驱动 Markdown RichParaCache 失效刷新
  uint64_t version() const noexcept { return version_.load(std::memory_order_acquire); }

 private:
  struct Entry {
    enum class State : uint8_t { Pending, BytesReady, Ready, Failed };
    State state = State::Pending;
    bool is_temp_file = false;
    std::wstring local_path;
    std::string raw_bytes;
    el::ImageHandle handle{};
    uint64_t last_use_seq = 0;
  };

  struct Job {
    std::wstring key;
    std::wstring resolved_local;
    bool is_http = false;
    el::WindowPostToken post_tok{};
  };

  void workerLoop();
  void evictIfNeededLocked(el::ImageStore* store);

  static constexpr size_t kMaxEntries = 64;
  static constexpr size_t kMaxImageBytes = 12u * 1024u * 1024u;

  std::mutex mu_;
  std::condition_variable cv_;
  std::unordered_map<std::wstring, Entry> entries_;
  std::deque<Job> queue_;
  el::ImageStore* bound_store_ = nullptr;
  uint64_t use_seq_ = 0;
  std::atomic<uint64_t> version_{1};
  std::stop_source stop_src_;
  bool stopping_ = false;
  std::thread worker_;
};

}  // namespace dsh::ui
