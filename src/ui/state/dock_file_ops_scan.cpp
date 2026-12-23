#include "ui/state/dock_file_ops.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "el/core/animation.h"
#include "exec/runtime/child_environment.h"
#include "ui/model/session_projector.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <chrono>
#  include <csignal>
#  include <sys/wait.h>
#  include <thread>
#  include <unistd.h>
#endif

#include "ui/state/dock_file_ops_internal.h"

namespace dsh::ui {

void scanWorkspaceFilesAsync(
    ThreadPool& pool,
    std::shared_ptr<agent::IExecutionWorld> world,
    std::stop_token stop,
    DockWorkbenchState::PostUiFn post_ui,
    std::function<void(std::vector<std::string>, std::vector<std::wstring>)> on_ui_done) {
  if (!world) return;
  pool.post([world = std::move(world), stop, post_ui = std::move(post_ui),
             on_ui_done = std::move(on_ui_done)]() mutable {
    std::vector<std::string> files_cache;
    std::vector<std::wstring> files_w;

    if (world->isRemote()) {
      // 远程 SFTP 工作区：通过 IExecutionWorld::listDir 广度优先扫描（最多 1600 文件、深度 4）
      struct RemoteDirTask {
        std::string rel;
        int depth = 0;
      };
      std::vector<RemoteDirTask> queue;
      queue.push_back({"", 0});
      size_t head = 0;
      constexpr size_t kMaxRemoteFiles = 1600;
      constexpr int kMaxRemoteDepth = 4;

      while (head < queue.size() && files_cache.size() < kMaxRemoteFiles && !stop.stop_requested()) {
        const RemoteDirTask cur = queue[head++];
        auto listed = world->listDir(cur.rel);
        if (!listed) continue;
        auto entries = std::move(listed.value());
        std::sort(entries.begin(), entries.end(), [](const agent::DirEntry& a, const agent::DirEntry& b) {
          return a.name < b.name;
        });
        for (const auto& entry : entries) {
          if (files_cache.size() >= kMaxRemoteFiles || stop.stop_requested()) break;
          if (entry.name.empty() || entry.name == "." || entry.name == "..") continue;
          const std::string rel = cur.rel.empty() ? entry.name : (cur.rel + "/" + entry.name);
          if (entry.is_dir) {
            if (isSkippedScanDir(entry.name)) continue;
            if (cur.depth < kMaxRemoteDepth) {
              queue.push_back({rel, cur.depth + 1});
            }
          } else {
            files_cache.push_back(rel);
            files_w.push_back(utf::utf8ToWide(rel));
          }
        }
      }
    } else {
      std::error_code ec;
      const std::filesystem::path root(utf::utf8ToWide(world->workspaceRoot()));
      const auto native_root = compat::toNativeLongPath(root);
      if (!root.empty() && std::filesystem::exists(native_root, ec) &&
          std::filesystem::is_directory(native_root, ec)) {
        struct QueueEntry {
          std::filesystem::path abs;
          std::string rel;
          int depth = 0;
        };
        std::vector<QueueEntry> queue;
        queue.push_back({native_root, "", 0});
        size_t head = 0;
        constexpr size_t kMaxFiles = 2000;
        constexpr int kMaxDepth = 5;

        while (head < queue.size() && files_cache.size() < kMaxFiles && !stop.stop_requested()) {
          const QueueEntry cur = queue[head++];
          std::vector<std::filesystem::directory_entry> entries;
          for (std::filesystem::directory_iterator it(
                   compat::toNativeLongPath(cur.abs),
                   std::filesystem::directory_options::skip_permission_denied, ec);
               !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            entries.push_back(*it);
          }
          ec.clear();
          std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            return a.path().filename().u8string() < b.path().filename().u8string();
          });

          for (const auto& entry : entries) {
            if (files_cache.size() >= kMaxFiles) break;
            const auto u8name = entry.path().filename().u8string();
            const std::string fname(reinterpret_cast<const char*>(u8name.data()), u8name.size());
            if (fname.empty()) continue;
            const std::string rel = cur.rel.empty() ? fname : (cur.rel + "/" + fname);
            std::error_code tec;
            if (entry.is_directory(tec) && !tec) {
              if (isSkippedScanDir(fname)) continue;
              if (cur.depth < kMaxDepth) {
                queue.push_back({entry.path(), rel, cur.depth + 1});
              }
            } else if (entry.is_regular_file(tec) && !tec) {
              files_cache.push_back(rel);
              files_w.push_back(utf::utf8ToWide(rel));
            }
          }
        }
      }
    }

    if (stop.stop_requested() || !post_ui || !on_ui_done) return;
    post_ui([cb = std::move(on_ui_done),
             files = std::move(files_cache),
             files_w = std::move(files_w)]() mutable {
      cb(std::move(files), std::move(files_w));
    }, el::PostScope::Recompose);
  });
}

}  // namespace dsh::ui
