#include "compat/paths.h"

#include "base/utf.h"

#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#if defined(_WIN32)
#  include <windows.h>
#  include <knownfolders.h>
#  include <objbase.h>
#  include <shlobj.h>
#endif

namespace dsh::compat {

namespace {

bool isSafeAsciiCodeUnit(char16_t u) noexcept {
  if (u > 0x7F || u == u'~') return false;
  const char c = static_cast<char>(u);
  return (c >= 'A' && c <= 'Z') ||
         (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') ||
         c == '.' || c == '_' || c == '-';
}

void appendEscapedCodeUnit(std::string& out, char16_t u) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "~%04X", static_cast<unsigned>(u));
  out.append(buf, 5);
}

std::string getEnvUtf8(const char* name) {
#if defined(_WIN32)
  const std::wstring wname = utf::utf8ToWide(name);
  if (const wchar_t* val = _wgetenv(wname.c_str()); val && *val) {
    return utf::wideToUtf8(val);
  }
  return {};
#else
  if (const char* val = std::getenv(name); val && *val) {
    return val;
  }
  return {};
#endif
}

}  // namespace

std::filesystem::path resolveDshHome(const std::optional<std::filesystem::path>& override_home) {
  if (override_home.has_value() && !override_home->empty()) {
    return std::filesystem::weakly_canonical(*override_home);
  }
  if (const std::string env_home = getEnvUtf8("DSH_HOME"); !env_home.empty()) {
    return std::filesystem::path(utf::utf8ToWide(env_home));
  }
#if defined(_WIN32)
  const std::string user_profile = getEnvUtf8("USERPROFILE");
  if (!user_profile.empty()) {
    return std::filesystem::path(utf::utf8ToWide(user_profile)) / L".dsh";
  }
  const std::string home = getEnvUtf8("HOME");
  if (!home.empty()) {
    return std::filesystem::path(utf::utf8ToWide(home)) / L".dsh";
  }
  return std::filesystem::current_path() / L".dsh";
#else
  const std::string home = getEnvUtf8("HOME");
  if (!home.empty()) {
    return std::filesystem::path(home) / ".dsh";
  }
  return std::filesystem::current_path() / ".dsh";
#endif
}

std::optional<std::filesystem::path> defaultWorkspaceDirectory() {
#if defined(_WIN32)
  PWSTR raw = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DONT_VERIFY, nullptr, &raw)) || raw == nullptr) {
    if (raw != nullptr) CoTaskMemFree(raw);
    return std::nullopt;
  }
  std::filesystem::path documents(raw);
  CoTaskMemFree(raw);
  if (documents.empty()) return std::nullopt;
  return documents / L"deepseek-harness" / L"default-workspace";
#elif defined(__linux__)
  FILE* pipe = popen("xdg-user-dir DOCUMENTS 2>/dev/null", "r");
  if (pipe == nullptr) return std::nullopt;
  char buf[4096] = {};
  const bool read_ok = std::fgets(buf, sizeof(buf), pipe) != nullptr;
  const int rc = pclose(pipe);
  if (!read_ok || rc != 0) return std::nullopt;
  std::string docs(buf);
  while (!docs.empty() && (docs.back() == '\n' || docs.back() == '\r')) docs.pop_back();
  if (docs.empty()) return std::nullopt;
  const std::string home = getEnvUtf8("HOME");
  if (!home.empty() && docs == home) return std::nullopt;
  std::filesystem::path dir(utf::utf8ToWide(docs));
  if (!dir.is_absolute()) return std::nullopt;
  return dir / "deepseek-harness" / "default-workspace";
#else
  return std::nullopt;
#endif
}

std::filesystem::path nativeDataDir(const std::filesystem::path& dsh_home) {
  return dsh_home / "dsh-native";
}

std::filesystem::path toNativeLongPath(const std::filesystem::path& p) {
#if defined(_WIN32)
  if (p.empty()) return p;
  std::error_code ec;
  std::filesystem::path abs = p.is_absolute() ? p : std::filesystem::absolute(p, ec);
  if (ec) abs = p;
  abs = abs.lexically_normal();
  abs.make_preferred();
  std::wstring w = abs.wstring();
  if (w.size() >= 220 && !w.starts_with(L"\\\\?\\")) {
    if (w.starts_with(L"\\\\")) {
      w = L"\\\\?\\UNC\\" + w.substr(2);
    } else {
      w = L"\\\\?\\" + w;
    }
    return std::filesystem::path(std::move(w));
  }
  return abs;
#else
  return p;
#endif
}

std::filesystem::path stripNativeLongPathPrefix(const std::filesystem::path& p) {
#if defined(_WIN32)
  std::wstring w = p.wstring();
  if (w.starts_with(L"\\\\?\\UNC\\")) {
    return std::filesystem::path(L"\\\\" + w.substr(8));
  }
  if (w.starts_with(L"\\\\?\\")) {
    return std::filesystem::path(w.substr(4));
  }
#endif
  return p;
}

std::string encodeSegment(std::string_view raw) {
  if (raw.empty()) {
    throw std::invalid_argument("cannot encode an empty path segment");
  }
  if (raw == ".") return "~002E";
  if (raw == "..") return "~002E~002E";

  const std::u16string u16 = utf::utf8ToUtf16(raw);
  std::string out;
  out.reserve(u16.size());
  for (char16_t u : u16) {
    if (isSafeAsciiCodeUnit(u)) {
      out.push_back(static_cast<char>(u));
    } else {
      appendEscapedCodeUnit(out, u);
    }
  }
  return out;
}

std::string projectKey(std::string_view cwd) {
  if (cwd.empty()) {
    throw std::invalid_argument("cannot encode an empty project path");
  }
  const std::u16string u16 = utf::utf8ToUtf16(cwd);
  std::string readable;
  readable.reserve(u16.size());
  bool separator_run = false;

  for (char16_t u : u16) {
    if (u == u'/' || u == u'\\' || u == u':') {
      if (!separator_run) readable.push_back('-');
      separator_run = true;
    } else if (isSafeAsciiCodeUnit(u)) {
      readable.push_back(static_cast<char>(u));
      separator_run = false;
    } else {
      appendEscapedCodeUnit(readable, u);
      separator_run = false;
    }
  }

  size_t start = 0;
  while (start < readable.size() && readable[start] == '-') ++start;
  std::string slug = (start < readable.size()) ? readable.substr(start) : std::string("root");
  if (slug.size() > 251) {
    slug.resize(251);
  }
  return "--" + slug + "--";
}

std::filesystem::path projectDir(const std::filesystem::path& sessions_root,
                                 const std::optional<std::string>& cwd) {
  if (!cwd.has_value() || cwd->empty()) {
    return sessions_root / "_no-cwd";
  }
  return sessions_root / projectKey(*cwd);
}

std::filesystem::path sessionDir(const std::filesystem::path& sessions_root,
                                 const std::optional<std::string>& cwd,
                                 std::string_view session_id) {
  return projectDir(sessions_root, cwd) / encodeSegment(session_id);
}

std::string generationLogFilename(int version, LogCompression compression) {
  const std::string ext = (compression == LogCompression::Zstd) ? ".jsonl.zstd" : ".jsonl";
  if (version == 0) {
    return "session" + ext;
  }
  return "session.v" + std::to_string(version) + ext;
}

std::optional<int> parseGenerationLogFilename(std::string_view filename, LogCompression& out_compression) {
  std::string_view base = filename;
  if (base.ends_with(".jsonl.zstd")) {
    out_compression = LogCompression::Zstd;
    base.remove_suffix(11);
  } else if (base.ends_with(".jsonl")) {
    out_compression = LogCompression::None;
    base.remove_suffix(6);
  } else {
    return std::nullopt;
  }

  if (base == "session") {
    return 0;
  }
  if (!base.starts_with("session.v")) {
    return std::nullopt;
  }
  const std::string_view ver_part = base.substr(9);
  if (ver_part.empty() || ver_part.front() == '0') {
    return std::nullopt;  // 禁止 session.v0 或前导零
  }
  int ver = 0;
  for (char c : ver_part) {
    if (c < '0' || c > '9') return std::nullopt;
    ver = ver * 10 + (c - '0');
    if (ver > 100000) return std::nullopt;
  }
  return ver;
}

std::filesystem::path generationLogPath(const std::filesystem::path& sessions_root,
                                        const std::optional<std::string>& cwd,
                                        std::string_view session_id,
                                        int version,
                                        LogCompression compression) {
  return sessionDir(sessions_root, cwd, session_id) / generationLogFilename(version, compression);
}

}  // namespace dsh::compat
