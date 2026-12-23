#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace dsh::log {

enum class Level : uint8_t {
  Trace = 0,
  Debug = 1,
  Info = 2,
  Warn = 3,
  Error = 4,
  Off = 5,
};

struct Config {
  Level min_level = Level::Info;
  bool stderr_enabled = true;
  std::filesystem::path file_path;  // 空则不写文件
  size_t max_file_bytes = 10u * 1024u * 1024u;
  int max_backups = 5;
};

void configure(const Config& cfg);
void setLevel(Level level);
Level level();
extern std::atomic<uint8_t> g_min_level;

// 高频短路判定内联，避免所有日志宏都走一次跨目标调用
inline bool isEnabled(Level lvl) noexcept {
  if (lvl == Level::Off) return false;
  return static_cast<uint8_t>(lvl) >= g_min_level.load(std::memory_order_relaxed);
}

// 自动脱敏文本中的常见 API Key / Bearer Token / x-api-key 头
std::string redactSecrets(std::string_view input);

void write(Level lvl, std::string_view tag, std::string_view message);

inline void trace(std::string_view tag, std::string_view msg) { write(Level::Trace, tag, msg); }
inline void debug(std::string_view tag, std::string_view msg) { write(Level::Debug, tag, msg); }
inline void info(std::string_view tag, std::string_view msg)  { write(Level::Info, tag, msg); }
inline void warn(std::string_view tag, std::string_view msg)  { write(Level::Warn, tag, msg); }
inline void error(std::string_view tag, std::string_view msg) { write(Level::Error, tag, msg); }

}  // namespace dsh::log

// 零开销分级短路日志宏：仅当对应级别启用时才求值消息表达式
#define DSH_LOG_ENABLED(lvl) (::dsh::log::isEnabled(lvl))
#define DSH_LOG(lvl, tag, expr)                \
  do {                                         \
    if (::dsh::log::isEnabled(lvl)) {          \
      ::dsh::log::write((lvl), (tag), (expr)); \
    }                                          \
  } while (0)
#define DSH_LOG_TRACE(tag, expr) DSH_LOG(::dsh::log::Level::Trace, (tag), (expr))
#define DSH_LOG_DEBUG(tag, expr) DSH_LOG(::dsh::log::Level::Debug, (tag), (expr))
#define DSH_LOG_INFO(tag, expr)  DSH_LOG(::dsh::log::Level::Info,  (tag), (expr))
#define DSH_LOG_WARN(tag, expr)  DSH_LOG(::dsh::log::Level::Warn,  (tag), (expr))
#define DSH_LOG_ERROR(tag, expr) DSH_LOG(::dsh::log::Level::Error, (tag), (expr))
