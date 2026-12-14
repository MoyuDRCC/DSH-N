#include "agent/agents_instructions_tracker.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace dsh::agent {

namespace {

constexpr size_t kMaxInstructionBytes = 65536;

std::string normalizePathKey(const std::filesystem::path& p) {
  std::error_code ec;
  auto weak = std::filesystem::weakly_canonical(p, ec);
  std::string s = utf::wideToUtf8((ec ? p : weak).wstring());
  for (char& c : s) {
    if (c == '\\') c = '/';
#ifdef _WIN32
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
  }
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return s;
}

std::string escapeSystemReminderClose(std::string_view body) {
  constexpr std::string_view kClose = "</system-reminder>";
  if (body.find(kClose) == std::string_view::npos) return std::string(body);
  std::string out;
  out.reserve(body.size() + 8);
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t hit = body.find(kClose, pos);
    if (hit == std::string_view::npos) {
      out.append(body.substr(pos));
      break;
    }
    out.append(body.substr(pos, hit - pos));
    out.append("<\\/system-reminder>");
    pos = hit + kClose.size();
  }
  return out;
}

}  // namespace

AgentsInstructionsTracker::AgentsInstructionsTracker(std::filesystem::path workspace_root)
    : workspace_root_(std::move(workspace_root)) {}

void AgentsInstructionsTracker::clear() {
  std::scoped_lock lk(mu_);
  tracked_.clear();
}

std::vector<llm::Message> AgentsInstructionsTracker::observeTouchedPath(std::string_view raw_path) {
  std::vector<llm::Message> injected;
  if (raw_path.empty() || workspace_root_.empty()) return injected;

  std::error_code ec;
  std::filesystem::path p(utf::utf8ToWide(raw_path));
  if (p.is_relative()) p = workspace_root_ / p;
  auto abs_p = std::filesystem::weakly_canonical(p, ec);
  if (ec) abs_p = p;

  std::filesystem::path dir = std::filesystem::is_directory(compat::toNativeLongPath(abs_p), ec)
                                  ? abs_p
                                  : abs_p.parent_path();
  const std::string root_key = normalizePathKey(workspace_root_);
  if (root_key.empty()) return injected;

  // 沿祖先目录链向上收集至工作区根（不含工作区根，根级 AGENTS.md 已在 bootstrap 注入）
  std::vector<std::filesystem::path> chain;
  for (int depth = 0; depth < 32 && !dir.empty(); ++depth) {
    const std::string cur_key = normalizePathKey(dir);
    if (cur_key == root_key) break;
    if (!cur_key.starts_with(root_key + "/")) break;
    chain.push_back(dir);
    const auto parent = dir.parent_path();
    if (parent == dir) break;
    dir = parent;
  }
  std::reverse(chain.begin(), chain.end());

  std::scoped_lock lk(mu_);
  for (const auto& d : chain) {
    for (const char* fname : {"AGENTS.md", "CLAUDE.md", "AGENTS.local.md", "CLAUDE.local.md"}) {
      const std::filesystem::path candidate = d / fname;
      const auto native_cand = compat::toNativeLongPath(candidate);
      if (!std::filesystem::is_regular_file(native_cand, ec) || ec) continue;

      const auto mtime = std::filesystem::last_write_time(native_cand, ec);
      const int64_t ticks = ec ? 0 : mtime.time_since_epoch().count();
      const std::string key = normalizePathKey(candidate);

      if (auto it = tracked_.find(key); it != tracked_.end() && it->second.mtime_ticks == ticks && ticks != 0) {
        continue;
      }

      std::ifstream ifs(native_cand, std::ios::binary);
      if (!ifs.is_open()) continue;
      // 多读 4 字节：仅对 UTF-8 文件按码点尾裁齐，非 UTF-8（Windows GBK/ACP）仅在末尾半个双字节字符时退 1 字节
      std::string raw_bytes;
      raw_bytes.resize(kMaxInstructionBytes + 4);
      ifs.read(raw_bytes.data(), static_cast<std::streamsize>(raw_bytes.size()));
      const size_t nread = static_cast<size_t>(ifs.gcount());
      raw_bytes.resize(nread);
      if (raw_bytes.empty()) continue;
      if (nread == kMaxInstructionBytes + 4 && !utf::isValidUtf8(raw_bytes)) {
        bool repaired_utf8 = false;
        for (size_t drop = 1; drop <= 3 && drop < raw_bytes.size(); ++drop) {
          if (utf::isValidUtf8(std::string_view(raw_bytes).substr(0, raw_bytes.size() - drop))) {
            raw_bytes.resize(raw_bytes.size() - drop);
            repaired_utf8 = true;
            break;
          }
        }
#ifdef _WIN32
        if (!repaired_utf8 && raw_bytes.size() > 1) {
          const int full_ok = MultiByteToWideChar(
              CP_ACP, MB_ERR_INVALID_CHARS, raw_bytes.data(), static_cast<int>(raw_bytes.size()), nullptr, 0);
          if (full_ok == 0) {
            const int trimmed_ok = MultiByteToWideChar(
                CP_ACP, MB_ERR_INVALID_CHARS, raw_bytes.data(), static_cast<int>(raw_bytes.size() - 1), nullptr, 0);
            if (trimmed_ok > 0) raw_bytes.pop_back();
          }
        }
#else
        (void)repaired_utf8;
#endif
      }
      std::string content = utf::normalizePipeBytesToUtf8(raw_bytes);
      if (content.size() > kMaxInstructionBytes) {
        content = utf::capUtf8Prefix(content, kMaxInstructionBytes);
      }
      if (content.empty()) continue;

      const std::string hash = crypto::sha256Hex(content);
      const auto existing_it = tracked_.find(key);
      if (existing_it != tracked_.end() && existing_it->second.sha256 == hash) {
        existing_it->second.mtime_ticks = ticks;
        continue;
      }
      const bool was_tracked = (existing_it != tracked_.end());
      tracked_[key] = TrackedDoc{ticks, hash};
      const std::string sha1_digest = crypto::sha1Hex(content);

      std::string rel = utf::wideToUtf8(std::filesystem::relative(candidate, workspace_root_, ec).wstring());
      if (ec || rel.empty()) rel = utf::wideToUtf8(candidate.wstring());
      for (char& c : rel) {
        if (c == '\\') c = '/';
      }
      const size_t first_slash = rel.find('/');
      const std::string_view first_seg = (first_slash == std::string::npos)
                                             ? std::string_view(rel)
                                             : std::string_view(rel).substr(0, first_slash);
      if (first_seg == "user-global" || first_seg == "agents-global") {
        rel = "./" + rel;
      }
      const size_t last_slash = rel.rfind('/');
      std::string scope = (last_slash == std::string::npos) ? std::string(".") : rel.substr(0, last_slash);
      scope.push_back('\0');
      scope += fname;

      llm::Message msg;
      msg.role = llm::Message::Role::User;
      msg.source = nlohmann::json{
          {"kind", "agent-instructions"},
          {"form", "instructions"},
          {"changes", nlohmann::json::array({
                          {
                              {"action", was_tracked ? "replace" : "set"},
                              {"scope", std::move(scope)},
                              {"path", rel},
                              {"digest", sha1_digest},
                          },
                      })},
      };
      llm::ContentBlock blk;
      blk.type = llm::ContentBlock::Type::Text;
      // 对齐原版 agent-instructions/src/render.ts：对含路径头的整个帧体转义 </system-reminder>
      blk.text = "<system-reminder>\n" +
                 escapeSystemReminderClose("Instructions from: " + rel + "\n\n" + content) +
                 "\n</system-reminder>";
      msg.content.push_back(std::move(blk));
      injected.push_back(std::move(msg));
    }
  }
  return injected;
}

}  // namespace dsh::agent
