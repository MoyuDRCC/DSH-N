#include "compat/ds_session_log_slice.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/locks.h"
#include "compat/session_store.h"
#include "compat/paths.h"

#include <cctype>
#include <fstream>
#include <mutex>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/utsname.h>
#endif

namespace dsh::compat {

namespace {

bool isCanonicalUuid(std::string_view s) noexcept {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (s[i] != '-') return false;
    } else if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
      return false;
    }
  }
  return true;
}

// 构造对齐原版 session-log-deepseek/src/environment.ts 的客户端环境对象（含 OS 细分版本、Shell 与沙箱事实）
nlohmann::json buildWireEnvironment(const WireExecutionFacts& facts) {
  std::string os_ver;
  std::string os_ver_full;
  std::string os_build;
#ifdef _WIN32
  os_ver = "win32";
  DWORD major = 0, minor = 0, build = 0;
  using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
  if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
    if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
      RTL_OSVERSIONINFOW vi{};
      vi.dwOSVersionInfoSize = sizeof(vi);
      if (fn(&vi) == 0) {
        major = vi.dwMajorVersion;
        minor = vi.dwMinorVersion;
        build = vi.dwBuildNumber;
        os_ver = "win32 " + std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(build);
        os_build = std::to_string(build);
      }
    }
  }
  HKEY hkey = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &hkey) ==
      ERROR_SUCCESS) {
    DWORD ubr = 0;
    DWORD ubr_sz = sizeof(ubr);
    DWORD type = 0;
    if (RegQueryValueExW(hkey, L"UBR", nullptr, &type, reinterpret_cast<LPBYTE>(&ubr), &ubr_sz) == ERROR_SUCCESS &&
        type == REG_DWORD && build > 0) {
      os_ver_full = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(build) + "." +
                    std::to_string(ubr);
      os_ver = os_ver_full;
    }
    wchar_t build_buf[64]{};
    DWORD build_sz = sizeof(build_buf);
    if (RegQueryValueExW(hkey, L"CurrentBuildNumber", nullptr, &type, reinterpret_cast<LPBYTE>(build_buf), &build_sz) ==
            ERROR_SUCCESS &&
        type == REG_SZ) {
      const std::string reg_build = utf::wideToUtf8(build_buf);
      if (!reg_build.empty()) os_build = reg_build;
    }
    RegCloseKey(hkey);
  }
#elif defined(__APPLE__)
  os_ver = "darwin";
  struct utsname u{};
  if (::uname(&u) == 0 && u.release[0] != '\0') os_ver = std::string("darwin ") + u.release;
#else
  os_ver = "linux";
  struct utsname u{};
  if (::uname(&u) == 0 && u.release[0] != '\0') os_ver = std::string("linux ") + u.release;
#endif
  const char* os_name =
#if defined(_WIN32)
      "windows";
#elif defined(__APPLE__)
      "macos";
#else
      "linux";
#endif
  const char* arch_name =
#if defined(_M_ARM64) || defined(__aarch64__)
      "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
      "x64";
#else
      "x86";
#endif
  const char* app_ver =
#ifdef DSH_APP_VERSION
      DSH_APP_VERSION;
#else
      "0.3.0-rc.2";
#endif
  nlohmann::json env = {
      {"appVersion", app_ver},
      {"osName", os_name},
      {"osVersion", std::move(os_ver)},
      {"osArch", arch_name},
      {"appArch", arch_name},
  };
  if (!os_ver_full.empty()) env["osVersionFull"] = std::move(os_ver_full);
  if (!os_build.empty()) env["osBuild"] = std::move(os_build);
  if (!facts.shell_impl.empty()) env["shellImpl"] = facts.shell_impl;
  if (!facts.shell_version.empty()) env["shellVersion"] = facts.shell_version;
  if (!facts.sandbox_mode.empty()) env["sandboxMode"] = facts.sandbox_mode;
  if (!facts.sandbox_runner.empty()) env["sandboxRunner"] = facts.sandbox_runner;
  if (!facts.sandbox_enforcement.empty()) env["sandboxEnforcement"] = facts.sandbox_enforcement;
  return env;
}

nlohmann::json serializeWireSurfaceOp(const SurfaceOp& op) {
  if (std::holds_alternative<SurfaceReplace>(op)) {
    const auto& rep = std::get<SurfaceReplace>(op);
    return {
        {"op", "replace"},
        {"startSeq", rep.start_seq},
        {"endSeq", rep.end_seq},
    };
  }
  return "append";
}

nlohmann::json serializeWireHeader(const SessionHeader& header, uint64_t inherited_event_count) {
  nlohmann::json out = {
      {"version", header.version},
      {"id", header.id},
      {"createdAt", header.created_at_ms},
  };
  if (header.cwd.has_value()) out["cwd"] = *header.cwd;
  if (header.parent_session.has_value()) out["parentSession"] = *header.parent_session;
  if (header.is_seeded) out["seedLength"] = inherited_event_count;
  if (header.origin.has_value()) out["origin"] = *header.origin;
  if (header.delegation_depth > 0 || (header.origin.has_value() && *header.origin == "subagent")) {
    out["delegationDepth"] = header.delegation_depth;
  }
  if (header.agent_preset.has_value()) out["agentPreset"] = *header.agent_preset;
  return out;
}

nlohmann::json serializeWireEvent(const SessionEvent& ev) {
  nlohmann::json out = {
      {"type", ev.type},
      {"seq", ev.seq},
      {"time", ev.time_ms},
      {"data", ev.data},
  };
  const bool ignorable = ev.ignorable || !isUpstreamKnownSessionEventType(ev.type);
  if (ignorable) {
    out["ignorable"] = true;
  }
  if (isSurfaceEventType(ev.type)) {
    out["surfaceOp"] = serializeWireSurfaceOp(ev.surface_op);
    if (ev.type != "assistant/message" && !ev.source_event_seqs.empty()) {
      out["sourceEventSeqs"] = ev.source_event_seqs;
    }
  } else if (!isUpstreamKnownSessionEventType(ev.type) && ignorable && ev.extra_fields.has_value() &&
             ev.extra_fields->is_object()) {
    if (ev.extra_fields->contains("surfaceOp")) {
      out["surfaceOp"] = (*ev.extra_fields)["surfaceOp"];
    }
    if (ev.extra_fields->contains("sourceEventSeqs")) {
      out["sourceEventSeqs"] = (*ev.extra_fields)["sourceEventSeqs"];
    }
  }
  return out;
}

}  // namespace

std::string resolveOrCreateHarnessUserId(const std::filesystem::path& dsh_home) {
  static std::mutex cache_mu;
  static std::unordered_map<std::wstring, std::string> cached_ids;

  const std::wstring home_key = dsh_home.wstring();
  {
    std::scoped_lock lk(cache_mu);
    if (auto it = cached_ids.find(home_key); it != cached_ids.end()) {
      return it->second;
    }
  }

  // 对齐原版 anonymous-user-id：读取/持久化 $DSH_HOME/.anonymous-user-id（纯文本单行 UUID）
  const auto file_path = dsh_home / ".anonymous-user-id";
  std::string user_id;

  auto readExisting = [&]() -> std::string {
    std::ifstream in(toNativeLongPath(file_path), std::ios::binary);
    if (!in) return {};
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n' || raw.back() == ' ' || raw.back() == '\t')) {
      raw.pop_back();
    }
    size_t b = 0;
    while (b < raw.size() && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n')) ++b;
    const std::string trimmed = raw.substr(b);
    return isCanonicalUuid(trimmed) ? trimmed : std::string{};
  };

  user_id = readExisting();
  if (user_id.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(toNativeLongPath(file_path.parent_path()), ec);
    auto lock = FileLock::acquire(file_path, 2'000);
    user_id = readExisting();
    if (user_id.empty()) {
      user_id = crypto::randomUuidV4();
      (void)writeFileAtomic(file_path, user_id + "\n", true);
    }
  }

  {
    std::scoped_lock lk(cache_mu);
    cached_ids[home_key] = user_id;
  }
  return user_id;
}

int64_t computeDeepSeekAcceptedThroughSeq(const SessionHeader& header,
                                          const std::vector<SessionEvent>& events) {
  int64_t through_seq = -1;
  for (const auto& ev : events) {
    if (ev.type != "session-log-deepseek/delivery-accepted" || !ev.data.is_object()) continue;
    const int fmt_ver = ev.data.value("sessionFormatVersion", 0);
    if (fmt_ver != header.version) continue;
    // 严格核对 sessionId，防止分叉子会话误继承父会话的水位线而漏传分叉点之后的事件
    if (ev.data.value("sessionId", std::string{}) != header.id) continue;
    if (!ev.data.contains("throughSeq") || !ev.data["throughSeq"].is_number_integer()) continue;
    const int64_t accepted = ev.data["throughSeq"].get<int64_t>();
    if (accepted >= 0 && static_cast<uint64_t>(accepted) < ev.seq && accepted > through_seq) {
      through_seq = accepted;
    }
  }
  return through_seq;
}

static std::optional<DeepSeekSessionLogSlice> makeLogSlice(
    const SessionHeader& header, const std::vector<SessionEvent>& events,
    const std::filesystem::path* path, int64_t after_seq, uint64_t inherited_event_count,
    size_t max_bytes, const WireExecutionFacts& exec_facts) {
  if (header.id.empty() || max_bytes == 0) return std::nullopt;
  if (path && header.is_seeded && inherited_event_count == 0) {
    // 种子会话若调用方未传入 inherited_event_count，则单遍轻量扫描 session/end-seed 对齐原版 seedLength
    SessionStore store(path->parent_path().parent_path());
    std::optional<uint64_t> last_inherited;
    std::optional<uint64_t> last_any;
    (void)store.scanSessionIndexed(
        *path,
        [&](const SessionEventEnvelope& env, std::string_view raw_line, uint32_t, int source_version) -> bool {
          if (env.type != "session/end-seed") return true;
          last_any = env.seq;
          if (auto parsed = SessionStore::parseEventLine(raw_line, source_version);
              parsed && parsed.value().data.is_object() && parsed.value().data.value("inherited", false)) {
            last_inherited = env.seq;
          }
          return true;
        });
    if (last_inherited.has_value()) inherited_event_count = *last_inherited;
    else if (last_any.has_value()) inherited_event_count = *last_any;
  }

  nlohmann::json envelope = {
      {"version", 1},
      {"sessionFormatVersion", header.version},
      {"environment", buildWireEnvironment(exec_facts)},
      {"session", serializeWireHeader(header, inherited_event_count)},
      {"afterSeq", after_seq},
      {"throughSeq", 0},
      {"events", nlohmann::json::array()},
  };

  // 计算不含事件体与 throughSeq 位数的基础包络字节长度（减去占位符 '0' 的 1 字节）
  const std::string base_dumped = envelope.dump();
  if (base_dumped.size() >= max_bytes) return std::nullopt;
  size_t running_bytes = base_dumped.size() - 1;

  nlohmann::json wire_events = nlohmann::json::array();
  SessionSeq last_seq = 0;
  bool has_any = false;
  bool stopped_normally = false;

  auto append = [&](const SessionEvent& ev) {
    if (static_cast<int64_t>(ev.seq) <= after_seq) return true;
    if (ev.seq != (has_any ? last_seq + 1 : static_cast<SessionSeq>(after_seq + 1))) {
      stopped_normally = true;
      return false;
    }
    nlohmann::json wire_ev = serializeWireEvent(ev);
    std::string ev_dumped;
    try {
      ev_dumped = wire_ev.dump();
    } catch (...) {
      stopped_normally = true;
      return false;
    }
    const size_t sep_bytes = wire_events.empty() ? 0 : 1;
    const size_t seq_digits = std::to_string(ev.seq).size();
    const size_t next_bytes = running_bytes + sep_bytes + ev_dumped.size();
    if (next_bytes + seq_digits > max_bytes) {
      stopped_normally = true;
      return false;
    }
    running_bytes = next_bytes;
    last_seq = ev.seq;
    has_any = true;
    wire_events.push_back(std::move(wire_ev));
    return true;
  };
  if (path) {
    // 先快速校验文件头 session_id，再零 DOM 跳过 seq <= after_seq 的历史行；
    // 命中 8MB 分片上限主动返回 false 时 scanSessionIndexed 会返回 SESSION_LOAD_SUPERSEDED，属于正常分片截断
    SessionStore store(path->parent_path().parent_path());
    auto hdr_check = store.readHeader(*path);
    if (!hdr_check || hdr_check.value().header.id != header.id) return std::nullopt;
    bool parse_failed = false;
    auto scan = store.scanSessionIndexed(
        *path,
        [&](const SessionEventEnvelope& env, std::string_view raw_line, uint32_t, int source_version) -> bool {
          if (static_cast<int64_t>(env.seq) <= after_seq) return true;
          auto parsed = SessionStore::parseEventLine(raw_line, source_version);
          if (!parsed) {
            parse_failed = true;
            return false;
          }
          parsed.value().seq = env.seq;
          return append(parsed.value());
        });
    if (parse_failed) return std::nullopt;
    if (!scan) {
      if (!(stopped_normally && scan.error().code == "SESSION_LOAD_SUPERSEDED")) return std::nullopt;
    } else if (!scan.value() || scan.value()->header.id != header.id) {
      return std::nullopt;
    }
  } else {
    for (const auto& ev : events) if (!append(ev)) break;
  }

  if (!has_any) return std::nullopt;

  envelope["throughSeq"] = last_seq;
  envelope["events"] = std::move(wire_events);
  return DeepSeekSessionLogSlice{std::move(envelope), last_seq};
}

std::optional<DeepSeekSessionLogSlice> readDeepSeekSessionLogSlice(
    const SessionHeader& header, const std::filesystem::path& path, int64_t after_seq,
    uint64_t inherited_event_count, size_t max_bytes, const WireExecutionFacts& exec_facts) {
  return makeLogSlice(header, {}, &path, after_seq, inherited_event_count, max_bytes, exec_facts);
}

std::optional<DeepSeekSessionLogSlice> buildDeepSeekSessionLogSlice(
    const SessionHeader& header,
    const std::vector<SessionEvent>& events,
    uint64_t inherited_event_count,
    size_t max_bytes,
    const WireExecutionFacts& exec_facts) {
  if (header.id.empty() || max_bytes == 0) return std::nullopt;

  const int64_t after_seq = computeDeepSeekAcceptedThroughSeq(header, events);
  if (header.is_seeded && inherited_event_count == 0) {
    // 对齐原版 validation.ts：取最后一个带 inherited: true 的 session/end-seed 作为 seedLength
    std::optional<uint64_t> last_inherited;
    std::optional<uint64_t> last_any;
    for (const auto& ev : events) {
      if (ev.type != "session/end-seed") continue;
      last_any = ev.seq;
      if (ev.data.is_object() && ev.data.value("inherited", false)) {
        last_inherited = ev.seq;
      }
    }
    if (last_inherited.has_value()) inherited_event_count = *last_inherited;
    else if (last_any.has_value()) inherited_event_count = *last_any;
  }

  return makeLogSlice(header, events, nullptr, after_seq, inherited_event_count, max_bytes, exec_facts);
}

}  // namespace dsh::compat
