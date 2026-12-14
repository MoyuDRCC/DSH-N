#include "base/log.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>

namespace dsh::log {

namespace {

struct State {
  std::mutex mu;
  Config cfg;
  std::ofstream file;
  size_t current_bytes = 0;
};

State& globalState() {
  static State s;
  return s;
}

std::atomic<uint8_t> g_min_level{static_cast<uint8_t>(Level::Info)};

bool isTokenChar(char c) noexcept {
  const unsigned char u = static_cast<unsigned char>(c);
  return std::isalnum(u) || c == '-' || c == '_' || c == '.' || c == '+' || c == '/' || c == '=';
}

bool matchCaseInsensitive(std::string_view s, size_t pos, std::string_view needle) noexcept {
  if (pos + needle.size() > s.size()) return false;
  for (size_t i = 0; i < needle.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(s[pos + i])) !=
        std::tolower(static_cast<unsigned char>(needle[i]))) {
      return false;
    }
  }
  return true;
}

const char* levelLabel(Level lvl) noexcept {
  switch (lvl) {
    case Level::Trace: return "TRACE";
    case Level::Debug: return "DEBUG";
    case Level::Info:  return "INFO ";
    case Level::Warn:  return "WARN ";
    case Level::Error: return "ERROR";
    case Level::Off:   return "OFF  ";
  }
  return "INFO ";
}

std::string formatUtcTimestamp() {
  const auto now = std::chrono::system_clock::now();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      now.time_since_epoch())
                      .count() %
                  1000;
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm_buf{};
#if defined(_WIN32)
  gmtime_s(&tm_buf, &t);
#else
  gmtime_r(&t, &tm_buf);
#endif
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, static_cast<int>(ms < 0 ? 0 : ms));
  return buf;
}

void rotateLocked(State& st) {
  if (st.cfg.file_path.empty()) return;
  if (st.file.is_open()) st.file.close();

  std::error_code ec;
  if (st.cfg.max_backups > 0) {
    for (int i = st.cfg.max_backups; i >= 1; --i) {
      auto dst = st.cfg.file_path;
      dst += "." + std::to_string(i);
      auto src = (i == 1) ? st.cfg.file_path : (std::filesystem::path(st.cfg.file_path).concat("." + std::to_string(i - 1)));
      if (std::filesystem::exists(src, ec)) {
        std::filesystem::rename(src, dst, ec);
      }
    }
  }
  st.file.open(st.cfg.file_path, std::ios::binary | std::ios::app);
  st.current_bytes = 0;
}

}  // namespace

std::string redactSecrets(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    // 1) "Bearer <token>"
    if (matchCaseInsensitive(input, i, "bearer ")) {
      out.append(input.substr(i, 7));
      i += 7;
      while (i < input.size() && input[i] == ' ') {
        out.push_back(input[i++]);
      }
      const size_t start = i;
      while (i < input.size() && isTokenChar(input[i])) ++i;
      if (i > start) {
        out.append("[REDACTED]");
      }
      continue;
    }
    // 2) "x-api-key: <token>" or "api-key: <token>"
    if (matchCaseInsensitive(input, i, "x-api-key:") || matchCaseInsensitive(input, i, "authorization:")) {
      const size_t colon = input.find(':', i);
      out.append(input.substr(i, colon - i + 1));
      i = colon + 1;
      while (i < input.size() && input[i] == ' ') {
        out.push_back(input[i++]);
      }
      while (i < input.size() && input[i] != '\r' && input[i] != '\n' && input[i] != ',' && input[i] != '"') {
        ++i;
      }
      out.append("[REDACTED]");
      continue;
    }
    // 3) "sk-<token>" (常见 OpenAI / DeepSeek / Anthropic key 前缀)
    if (i + 12 <= input.size() &&
        (input.substr(i, 3) == "sk-" || input.substr(i, 4) == "dsk-")) {
      const size_t prefix = (input[i] == 's') ? 3 : 4;
      size_t j = i + prefix;
      while (j < input.size() && isTokenChar(input[j])) ++j;
      if (j - (i + prefix) >= 8) {
        out.append(input.substr(i, prefix));
        out.append("[REDACTED]");
        i = j;
        continue;
      }
    }
    out.push_back(input[i++]);
  }
  return out;
}

void configure(const Config& cfg) {
  auto& st = globalState();
  std::scoped_lock lk(st.mu);
  if (st.file.is_open()) st.file.close();
  st.cfg = cfg;
  g_min_level.store(static_cast<uint8_t>(cfg.min_level), std::memory_order_relaxed);
  st.current_bytes = 0;

  if (!cfg.file_path.empty()) {
    std::error_code ec;
    if (cfg.file_path.has_parent_path()) {
      std::filesystem::create_directories(cfg.file_path.parent_path(), ec);
    }
    if (std::filesystem::exists(cfg.file_path, ec)) {
      st.current_bytes = static_cast<size_t>(std::filesystem::file_size(cfg.file_path, ec));
    }
    st.file.open(cfg.file_path, std::ios::binary | std::ios::app);
  }
}

void setLevel(Level lvl) {
  auto& st = globalState();
  std::scoped_lock lk(st.mu);
  st.cfg.min_level = lvl;
  g_min_level.store(static_cast<uint8_t>(lvl), std::memory_order_relaxed);
}

Level level() {
  return static_cast<Level>(g_min_level.load(std::memory_order_relaxed));
}

bool isEnabled(Level lvl) noexcept {
  if (lvl == Level::Off) return false;
  return static_cast<uint8_t>(lvl) >= g_min_level.load(std::memory_order_relaxed);
}

void write(Level lvl, std::string_view tag, std::string_view message) {
  if (!isEnabled(lvl)) {
    return;
  }
  const std::string safe = redactSecrets(message);
  const std::string ts = formatUtcTimestamp();
  std::string line;
  line.reserve(ts.size() + tag.size() + safe.size() + 16);
  line.append(ts);
  line.append(" [");
  line.append(levelLabel(lvl));
  line.append("] [");
  line.append(tag);
  line.append("] ");
  line.append(safe);
  line.push_back('\n');

  auto& st = globalState();
  std::scoped_lock lk(st.mu);
  if (st.cfg.stderr_enabled) {
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fflush(stderr);
  }
  if (st.file.is_open()) {
    if (st.cfg.max_file_bytes > 0 && st.current_bytes + line.size() > st.cfg.max_file_bytes) {
      rotateLocked(st);
    }
    if (st.file.is_open()) {
      st.file.write(line.data(), static_cast<std::streamsize>(line.size()));
      st.file.flush();
      st.current_bytes += line.size();
    }
  }
}

}  // namespace dsh::log
