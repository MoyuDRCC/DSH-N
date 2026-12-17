#pragma once

#include "base/crypto.h"
#include "base/utf.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::test {

// 轻量进程内测试计数底座：供 tests/ 各模块独立可执行测试复用，零外部依赖
struct TestRegistry {
  int failures = 0;
  int checks = 0;
  int cases = 0;
};

inline TestRegistry& globalRegistry() noexcept {
  static TestRegistry reg;
  return reg;
}

inline void initConsoleUtf8() noexcept {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
#endif
}

inline void recordCheck(bool ok, const char* expr, const char* file, int line) {
  auto& reg = globalRegistry();
  ++reg.checks;
  if (!ok) {
    ++reg.failures;
    std::cerr << "[FAIL] " << file << ":" << line << " -> " << expr << '\n';
  }
}

template <typename Fn>
inline void runCase(std::string_view name, Fn&& fn) {
  auto& reg = globalRegistry();
  ++reg.cases;
  const int before = reg.failures;
  std::cout << "[CASE] " << name << "..." << std::endl;
  try {
    fn();
  } catch (const std::exception& ex) {
    ++reg.failures;
    std::cerr << "[EXCEPTION] " << name << ": " << ex.what() << '\n';
  } catch (...) {
    ++reg.failures;
    std::cerr << "[EXCEPTION] " << name << ": unknown exception\n";
  }
  if (reg.failures == before) {
    std::cout << "  [OK] " << name << '\n';
  }
}

inline int finishAndReturn(std::string_view suite_name) {
  const auto& reg = globalRegistry();
  if (reg.failures == 0) {
    std::cout << "[PASS] " << suite_name << " (" << reg.cases << " cases, " << reg.checks << " checks)\n";
    return 0;
  }
  std::cerr << "[FAIL] " << suite_name << ": " << reg.failures << " of " << reg.checks << " check(s) failed.\n";
  return 1;
}

// 隔离临时目录 RAII 句柄：构造自动创建唯一子目录，析构尽力清理
struct ScopedTempDir {
  std::filesystem::path path;

  explicit ScopedTempDir(std::string_view prefix = "dsh_test_") {
    const std::string dir_name = std::string(prefix) + crypto::randomUuidV4().substr(0, 10);
#ifdef _WIN32
    path = std::filesystem::temp_directory_path() / std::filesystem::path(utf::utf8ToWide(dir_name));
#else
    path = std::filesystem::temp_directory_path() / std::filesystem::path(dir_name);
#endif
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  std::filesystem::path writeText(std::string_view rel_path, std::string_view content) const {
#ifdef _WIN32
    const auto full = path / std::filesystem::path(utf::utf8ToWide(rel_path));
#else
    const auto full = path / std::filesystem::path(rel_path);
#endif
    std::error_code ec;
    std::filesystem::create_directories(full.parent_path(), ec);
    std::ofstream out(full, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return full;
  }
};

// 环境变量作用域守卫：Windows 走宽字符 _wgetenv/_wputenv_s 避免 UTF-8 与 CP_ACP 错码，退出作用域精确还原旧值
struct ScopedEnvVar {
#ifdef _WIN32
  std::wstring wname;
  std::optional<std::wstring> prev_w;

  ScopedEnvVar(std::string env_name, std::string_view value) : wname(utf::utf8ToWide(env_name)) {
    if (const wchar_t* old = _wgetenv(wname.c_str()); old != nullptr) {
      prev_w = std::wstring(old);
    }
    _wputenv_s(wname.c_str(), utf::utf8ToWide(value).c_str());
  }

  ~ScopedEnvVar() {
    if (prev_w.has_value()) {
      _wputenv_s(wname.c_str(), prev_w->c_str());
    } else {
      _wputenv_s(wname.c_str(), L"");
    }
  }
#else
  std::string name;
  std::optional<std::string> prev;

  ScopedEnvVar(std::string env_name, std::string_view value) : name(std::move(env_name)) {
    if (const char* old = std::getenv(name.c_str()); old != nullptr) {
      prev = std::string(old);
    }
    setenv(name.c_str(), std::string(value).c_str(), 1);
  }

  ~ScopedEnvVar() {
    if (prev.has_value()) {
      setenv(name.c_str(), prev->c_str(), 1);
    } else {
      unsetenv(name.c_str());
    }
  }
#endif

  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

}  // namespace dsh::test

#define DSH_CHECK(expr) ::dsh::test::recordCheck(static_cast<bool>(expr), #expr, __FILE__, __LINE__)
#define DSH_RUN_CASE(name, fn) ::dsh::test::runCase((name), (fn))
