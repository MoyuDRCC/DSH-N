#include "exec/world/file_search.h"

#include "agent/tool_batch.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "exec/runtime/child_environment.h"
#include "exec/runtime/shell_probe.h"
#include "exec/world/gitignore_matcher.h"
#include "libregexp.h"
#include "quickjs.h"

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace dsh::exec {

namespace {

constexpr size_t kMaxSingleLineDisplayBytes = 2000;
constexpr size_t kBinaryProbeBytes = 8192;
constexpr uintmax_t kMaxContextFileBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxRipgrepStdoutBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxRipgrepStderrBytes = 64u * 1024u;

constexpr std::array<std::string_view, 6> kVcsExcludedDirs = {
    ".git", ".svn", ".hg", ".bzr", ".jj", ".sl",
};

bool isVcsOrHeavyExcludedDir(std::string_view name) noexcept {
  for (std::string_view vcs : kVcsExcludedDirs) {
    if (name == vcs) return true;
  }
  return name == "node_modules" || name == ".vs";
}

bool isWithinDir(const std::filesystem::path& candidate, const std::filesystem::path& root) {
  auto c_it = candidate.begin();
  auto r_it = root.begin();
  for (; r_it != root.end(); ++r_it, ++c_it) {
    if (c_it == candidate.end()) return false;
#if defined(_WIN32)
    std::string cs = utf::wideToUtf8(c_it->wstring());
    std::string rs = utf::wideToUtf8(r_it->wstring());
    std::transform(cs.begin(), cs.end(), cs.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::transform(rs.begin(), rs.end(), rs.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (cs != rs) return false;
#else
    if (*c_it != *r_it) return false;
#endif
  }
  return true;
}

// 格式化展示路径：位于工作区内返回相对路径，跨盘符或工作区外保留规范绝对路径（绝不产出空路径）
std::string formatDisplayPath(const std::filesystem::path& abs_path, const std::filesystem::path& workspace_root) {
  std::error_code ec;
  if (isWithinDir(abs_path, workspace_root)) {
    const auto rel = std::filesystem::relative(abs_path, workspace_root, ec);
    if (!ec && !rel.empty()) {
      std::string s = utf::wideToUtf8(rel.wstring());
      std::replace(s.begin(), s.end(), '\\', '/');
      if (s != ".") return s;
    }
  }
  std::string abs_s = utf::wideToUtf8(abs_path.wstring());
  std::replace(abs_s.begin(), abs_s.end(), '\\', '/');
  return abs_s;
}

std::string formatRelativeToBase(const std::filesystem::path& abs_path, const std::filesystem::path& base_dir) {
  std::error_code ec;
  const auto rel = std::filesystem::relative(abs_path, base_dir, ec);
  if (!ec && !rel.empty()) {
    std::string s = utf::wideToUtf8(rel.wstring());
    std::replace(s.begin(), s.end(), '\\', '/');
    if (s != ".") return s;
  }
  return utf::wideToUtf8(abs_path.filename().wstring());
}

bool containsCaseFold(std::string_view haystack, std::string_view needle, bool case_sensitive) {
  if (needle.empty()) return true;
  if (case_sensitive) return haystack.find(needle) != std::string_view::npos;
  auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                        [](char a, char b) {
                          return std::tolower(static_cast<unsigned char>(a)) ==
                                 std::tolower(static_cast<unsigned char>(b));
                        });
  return it != haystack.end();
}

bool hasRegexMetacharacters(std::string_view s) noexcept {
  for (char c : s) {
    switch (c) {
      case '.': case '^': case '$': case '*': case '+': case '?':
      case '(': case ')': case '[': case ']': case '{': case '}':
      case '\\': case '|':
        return true;
      default:
        break;
    }
  }
  return false;
}

bool isPureAscii(std::string_view s) noexcept {
  for (unsigned char c : s) {
    if (c >= 0x80u) return false;
  }
  return true;
}

// 轻量 UTF-8 -> UTF-16 解码器，供 libregexp 在含中文或非 ASCII 行上执行精确字符匹配
void utf8ToUtf16(std::string_view src, std::u16string& out) {
  out.clear();
  out.reserve(src.size());
  size_t i = 0;
  const size_t n = src.size();
  while (i < n) {
    const uint8_t c0 = static_cast<uint8_t>(src[i]);
    if (c0 < 0x80u) {
      out.push_back(static_cast<char16_t>(c0));
      ++i;
      continue;
    }
    uint32_t cp = 0xFFFDu;
    size_t adv = 1;
    if ((c0 & 0xE0u) == 0xC0u && i + 1 < n) {
      const uint8_t c1 = static_cast<uint8_t>(src[i + 1]);
      if ((c1 & 0xC0u) == 0x80u) {
        cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
        adv = 2;
      }
    } else if ((c0 & 0xF0u) == 0xE0u && i + 2 < n) {
      const uint8_t c1 = static_cast<uint8_t>(src[i + 1]);
      const uint8_t c2 = static_cast<uint8_t>(src[i + 2]);
      if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u) {
        cp = ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
        adv = 3;
      }
    } else if ((c0 & 0xF8u) == 0xF0u && i + 3 < n) {
      const uint8_t c1 = static_cast<uint8_t>(src[i + 1]);
      const uint8_t c2 = static_cast<uint8_t>(src[i + 2]);
      const uint8_t c3 = static_cast<uint8_t>(src[i + 3]);
      if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u && (c3 & 0xC0u) == 0x80u) {
        cp = ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
        adv = 4;
      }
    }
    i += adv;
    if (cp <= 0xFFFFu) {
      out.push_back(static_cast<char16_t>(cp));
    } else if (cp <= 0x10FFFFu) {
      cp -= 0x10000u;
      out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
    } else {
      out.push_back(static_cast<char16_t>(0xFFFDu));
    }
  }
}

// 剥离 ripgrep/PCRE 风格的前置内联标志（如 (?i)、(?m)、(?s)、(?-i)）并转换为 libregexp 标志位
struct ParsedRegexSpec {
  std::string pattern;
  int flags = 0;
};

ParsedRegexSpec parseInlineRegexFlags(std::string_view raw, bool case_sensitive) {
  ParsedRegexSpec out;
  out.flags = case_sensitive ? 0 : LRE_FLAG_IGNORECASE;
  std::string_view sv = raw;
  while (sv.starts_with("(?")) {
    const size_t close = sv.find(')', 2);
    if (close == std::string_view::npos || close == 2) break;
    const std::string_view spec = sv.substr(2, close - 2);
    bool valid_flag_block = true;
    int next_flags = out.flags;
    bool neg = false;
    for (char c : spec) {
      if (c == '-') {
        neg = true;
        continue;
      }
      int bit = 0;
      if (c == 'i') bit = LRE_FLAG_IGNORECASE;
      else if (c == 'm') bit = LRE_FLAG_MULTILINE;
      else if (c == 's') bit = LRE_FLAG_DOTALL;
      else if (c == 'u') bit = LRE_FLAG_UNICODE;
      else {
        valid_flag_block = false;
        break;
      }
      if (neg) next_flags &= ~bit;
      else next_flags |= bit;
    }
    if (!valid_flag_block) break;
    out.flags = next_flags;
    sv.remove_prefix(close + 1);
  }
  out.pattern = std::string(sv);
  return out;
}

// 将 ripgrep 风格的简写脚本属性（如 \p{Han}、\P{Latin}）改写为 ECMAScript 标准语法 \p{sc=Han}
std::optional<std::string> rewriteBareUnicodeScriptProps(std::string_view pat) {
  std::string out;
  out.reserve(pat.size() + 16);
  bool changed = false;
  for (size_t i = 0; i < pat.size(); ++i) {
    if (pat[i] == '\\' && i + 3 < pat.size() && (pat[i + 1] == 'p' || pat[i + 1] == 'P') && pat[i + 2] == '{') {
      const size_t close = pat.find('}', i + 3);
      if (close != std::string_view::npos) {
        const std::string_view body = pat.substr(i + 3, close - (i + 3));
        if (!body.empty() && body.find('=') == std::string_view::npos) {
          out.push_back('\\');
          out.push_back(pat[i + 1]);
          out.append("{sc=");
          out.append(body);
          out.push_back('}');
          i = close;
          changed = true;
          continue;
        }
      }
    }
    if (pat[i] == '\\' && i + 1 < pat.size()) {
      out.push_back(pat[i]);
      out.push_back(pat[i + 1]);
      ++i;
      continue;
    }
    out.push_back(pat[i]);
  }
  if (!changed) return std::nullopt;
  return out;
}

int onLreInterrupt(JSContext* /*ctx*/, void* opaque) {
  const auto* stop = static_cast<const std::stop_token*>(opaque);
  return (stop && stop->stop_requested()) ? 1 : 0;
}

// 基于 QuickJS-NG libregexp 的线程私有正则执行器：
// - 每个工作线程独享轻量 JSRuntime + JSContextRaw（无 JS 内置库加载，零锁竞争）
// - 默认采用 Annex-B 兼容模式（容忍孤立 '}' / ']' 等常见正则写法），命中 \p{}/\u{} 时自动启用 Unicode 模式
// - 通过 JS_SetInterruptHandler 接入 std::stop_token，防止病态回溯阻塞取消
class LreRegexRunner {
public:
  LreRegexRunner() = default;
  ~LreRegexRunner() { reset(); }

  LreRegexRunner(const LreRegexRunner&) = delete;
  LreRegexRunner& operator=(const LreRegexRunner&) = delete;

  Result<void> compile(std::string_view raw_pattern, bool case_sensitive, const std::stop_token* stop) {
    reset();
    const ParsedRegexSpec spec = parseInlineRegexFlags(raw_pattern, case_sensitive);

    rt_ = JS_NewRuntime();
    if (!rt_) {
      return Error::make(ErrorDomain::Tool, "REGEX_INIT_FAILED", "Failed to initialize QuickJS regex runtime");
    }
    JS_SetMaxStackSize(rt_, 1024u * 1024u);
    JS_UpdateStackTop(rt_);
    if (stop) {
      JS_SetInterruptHandler(rt_, &onLreInterrupt, const_cast<std::stop_token*>(stop));
    }
    ctx_ = JS_NewContextRaw(rt_);
    if (!ctx_) {
      reset();
      return Error::make(ErrorDomain::Tool, "REGEX_INIT_FAILED", "Failed to initialize QuickJS regex context");
    }

    int bc_len = 0;
    char err_msg[256]{};
    const bool wants_unicode =
        (spec.flags & LRE_FLAG_UNICODE) != 0 ||
        spec.pattern.find("\\p{") != std::string::npos ||
        spec.pattern.find("\\P{") != std::string::npos ||
        spec.pattern.find("\\u{") != std::string::npos;
    if (wants_unicode) {
      // 显式使用 \p{}/\P{}/\u{} 时严格按 Unicode 模式编译，绝不静默回退 Annex-B 将 \p 吞成字面量 'p'
      bc_ = lre_compile(&bc_len, err_msg, static_cast<int>(sizeof(err_msg)),
                        spec.pattern.data(), spec.pattern.size(), spec.flags | LRE_FLAG_UNICODE, ctx_);
      if (!bc_) {
        if (auto rewritten = rewriteBareUnicodeScriptProps(spec.pattern); rewritten.has_value()) {
          char rw_err[256]{};
          bc_ = lre_compile(&bc_len, rw_err, static_cast<int>(sizeof(rw_err)),
                            rewritten->data(), rewritten->size(), spec.flags | LRE_FLAG_UNICODE, ctx_);
        }
      }
    } else {
      bc_ = lre_compile(&bc_len, err_msg, static_cast<int>(sizeof(err_msg)),
                        spec.pattern.data(), spec.pattern.size(), spec.flags, ctx_);
    }
    if (!bc_) {
      const std::string detail = err_msg[0] ? std::string(err_msg) : std::string("syntax error");
      reset();
      return Error::make(ErrorDomain::Tool, "INVALID_REGEX",
                         "Invalid regular expression in grep pattern: " + detail);
    }

    const int cap_cnt = std::max(1, lre_get_capture_count(bc_));
    captures_.assign(static_cast<size_t>(cap_cnt) * 2u, nullptr);
    return Result<void>::success();
  }

  bool search(std::string_view line) {
    if (!bc_ || !ctx_) return false;
    JS_UpdateStackTop(rt_);
    if (isPureAscii(line)) {
      const int rc = lre_exec(captures_.data(), bc_,
                              reinterpret_cast<const uint8_t*>(line.data()),
                              0, static_cast<int>(line.size()), 0, ctx_);
      return rc == 1;
    }
    utf8ToUtf16(line, u16_scratch_);
    const int rc = lre_exec(captures_.data(), bc_,
                            reinterpret_cast<const uint8_t*>(u16_scratch_.data()),
                            0, static_cast<int>(u16_scratch_.size()), 1, ctx_);
    return rc == 1;
  }

private:
  void reset() {
    if (bc_ && ctx_) {
      js_free(ctx_, bc_);
      bc_ = nullptr;
    }
    if (ctx_) {
      JS_FreeContext(ctx_);
      ctx_ = nullptr;
    }
    if (rt_) {
      JS_FreeRuntime(rt_);
      rt_ = nullptr;
    }
    captures_.clear();
  }

  JSRuntime* rt_ = nullptr;
  JSContext* ctx_ = nullptr;
  uint8_t* bc_ = nullptr;
  std::vector<uint8_t*> captures_;
  std::u16string u16_scratch_;
};

#if defined(_WIN32)
std::wstring quoteWinArg(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
    return std::wstring(arg);
  }
  std::wstring out;
  out.push_back(L'"');
  for (size_t i = 0; i < arg.size(); ++i) {
    size_t backslashes = 0;
    while (i < arg.size() && arg[i] == L'\\') {
      ++backslashes;
      ++i;
    }
    if (i == arg.size()) {
      out.append(backslashes * 2, L'\\');
      break;
    } else if (arg[i] == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
    } else {
      out.append(backslashes, L'\\');
      out.push_back(arg[i]);
    }
  }
  out.push_back(L'"');
  return out;
}

struct DirectProcOutput {
  bool spawned = false;
  int exit_code = -1;
  std::string stdout_data;
  std::string stderr_data;
};

// 无 Shell 直连执行 rg.exe（纯 argv 向量传递，避免任何引号转义与命令行注入风险）
DirectProcOutput runRipgrepWin32(const std::string& rg_exe_utf8,
                                 const std::filesystem::path& cwd,
                                 const std::vector<std::string>& args,
                                 std::stop_token stop) {
  DirectProcOutput res;
  std::wstring cmdline = quoteWinArg(utf::utf8ToWide(rg_exe_utf8));
  for (const auto& a : args) {
    cmdline.push_back(L' ');
    cmdline.append(quoteWinArg(utf::utf8ToWide(a)));
  }

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE out_r = nullptr, out_w = nullptr;
  HANDLE err_r = nullptr, err_w = nullptr;
  if (!CreatePipe(&out_r, &out_w, &sa, 0)) return res;
  if (!CreatePipe(&err_r, &err_w, &sa, 0)) {
    CloseHandle(out_r);
    CloseHandle(out_w);
    return res;
  }
  SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

  HANDLE nul_in = CreateFileW(
      L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = out_w;
  si.hStdError = err_w;
  si.hStdInput = (nul_in != INVALID_HANDLE_VALUE) ? nul_in : nullptr;

  PROCESS_INFORMATION pi{};
  const std::wstring cwd_w = cwd.wstring();
  // 统一 ChildEnvironment：rg.exe 只继承净化后的宿主变量。
  std::vector<wchar_t> env_block = buildChildEnvironmentBlock({});
  const BOOL ok = CreateProcessW(
      nullptr,
      cmdline.data(),
      nullptr,
      nullptr,
      TRUE,
      CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
      env_block.data(),
      cwd_w.empty() ? nullptr : cwd_w.c_str(),
      &si,
      &pi);

  CloseHandle(out_w);
  CloseHandle(err_w);
  if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
  if (!ok) {
    CloseHandle(out_r);
    CloseHandle(err_r);
    return res;
  }
  res.spawned = true;

  // 绑定 Job Object（关闭句柄即回收整棵进程树），确保 rg.exe 在取消或 30s 超时时无残留子进程
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    AssignProcessToJobObject(job, pi.hProcess);
  }

  // 通过共享堆状态保护句柄关闭与异步看门狗/取消回调互斥，杜绝已关闭句柄误杀与栈悬空
  struct RgKillState {
    std::mutex mu;
    HANDLE proc = nullptr;
    HANDLE job = nullptr;
    bool killed = false;
    bool closed = false;

    void killOnce() {
      std::scoped_lock lk(mu);
      if (closed || killed) return;
      killed = true;
      if (job != nullptr) TerminateJobObject(job, 1);
      if (proc != nullptr) TerminateProcess(proc, 1);
    }

    void markClosed() {
      std::scoped_lock lk(mu);
      closed = true;
      proc = nullptr;
      job = nullptr;
    }
  };
  auto kill_state = std::make_shared<RgKillState>();
  kill_state->proc = pi.hProcess;
  kill_state->job = job;

  // 复用全局单线程看门狗挂接 30s 墙钟超时（零额外线程创建开销，对齐原版 SEARCH_TIMEOUT_MS）
  const uint64_t wd_ticket = agent::sharedToolDeadlineWatchdog().arm(
      std::chrono::steady_clock::now() + std::chrono::seconds(30),
      [kill_state]() { kill_state->killOnce(); });

  {
    std::stop_callback stop_cb(stop, [kill_state]() { kill_state->killOnce(); });

    auto drainPipe = [](HANDLE h, std::string& dst, size_t max_bytes, auto&& on_limit) {
      char buf[8192];
      DWORD got = 0;
      while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) {
        if (dst.size() < max_bytes) {
          const size_t take = std::min<size_t>(got, max_bytes - dst.size());
          dst.append(buf, take);
        } else {
          on_limit();
        }
      }
    };

    std::thread err_reader(drainPipe, err_r, std::ref(res.stderr_data), kMaxRipgrepStderrBytes, []() {});
    drainPipe(out_r, res.stdout_data, kMaxRipgrepStdoutBytes, [&]() { kill_state->killOnce(); });
    err_reader.join();
  }

  agent::sharedToolDeadlineWatchdog().disarm(wd_ticket);

  WaitForSingleObject(pi.hProcess, 2000);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  res.exit_code = static_cast<int>(code);

  // 先标记句柄已关闭再释放内核句柄，确保迟到的看门狗回调绝不触碰已关闭句柄
  kill_state->markClosed();
  CloseHandle(out_r);
  CloseHandle(err_r);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (job != nullptr) CloseHandle(job);
  return res;
}
#endif

// 当宿主存在 ripgrep 且当前请求适合直连通道时返回结果；返回 std::nullopt 表示回退内置引擎
std::optional<Result<std::vector<agent::SearchMatch>>> trySearchWithRipgrep(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& resolved_target,
    const agent::SearchRequest& req,
    std::stop_token stop) {
#if !defined(_WIN32)
  (void)workspace_root;
  (void)resolved_target;
  (void)req;
  (void)stop;
  return std::nullopt;
#else
  const std::string& rg_path = detectHostShellRuntime().ripgrep_path;
  if (rg_path.empty()) return std::nullopt;
  if (!req.is_glob && req.context_lines > 0) return std::nullopt;

  auto normalizeGlobSlashes = [](std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
  };

  std::vector<std::string> argv;
  if (req.is_glob) {
    argv.push_back("--files");
    argv.push_back("--glob=" + normalizeGlobSlashes(req.pattern));
    // 不传 --sort=modified，保持 ripgrep 并行目录遍历以提升大仓库召回速度
    for (std::string_view vcs : kVcsExcludedDirs) {
      argv.push_back("--glob=!**/" + std::string(vcs));
      argv.push_back("--glob=!**/" + std::string(vcs) + "/**");
    }
  } else {
    argv.push_back("--json");
    argv.push_back("--regexp=" + req.pattern);
    if (!req.case_sensitive) argv.push_back("-i");
    if (!req.use_regex) argv.push_back("-F");
    if (!req.file_glob.empty()) argv.push_back("--glob=" + normalizeGlobSlashes(req.file_glob));
    for (std::string_view vcs : kVcsExcludedDirs) {
      argv.push_back("--glob=!**/" + std::string(vcs) + "/**");
    }
  }

  // 始终显式传入 -- <target>（根目录传 "."），彻底杜绝 ripgrep 在 GUI/管道环境下误判读取 stdin
  std::error_code ec;
  const bool same_as_root = std::filesystem::equivalent(resolved_target, workspace_root, ec) && !ec;
  argv.push_back("--");
  argv.push_back(same_as_root ? std::string{"."} : formatDisplayPath(resolved_target, workspace_root));

  DirectProcOutput proc = runRipgrepWin32(rg_path, workspace_root, argv, stop);
  if (!proc.spawned) return std::nullopt;
  if (stop.stop_requested()) return std::vector<agent::SearchMatch>{};

  std::vector<agent::SearchMatch> out;
  out.reserve(std::min<size_t>(req.max_results, 256));

  if (req.is_glob) {
    // 解析 rg --files 输出并检测是否超出上限（超出时切 --sort=path 重跑一次，兼顾速度与确定性前缀）
    auto collectGlobLines = [&](const std::string& stdout_data, bool& hit_cap) {
      std::vector<agent::SearchMatch> res;
      res.reserve(std::min<size_t>(req.max_results, 256));
      hit_cap = false;
      std::istringstream iss(stdout_data);
      std::string line;
      while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (res.size() >= req.max_results) {
          hit_cap = true;
          break;
        }
        std::replace(line.begin(), line.end(), '\\', '/');
        while (line.starts_with("./")) line.erase(0, 2);
        res.push_back(agent::SearchMatch{std::move(line), 0, {}});
      }
      return res;
    };

    bool hit_cap = false;
    out = collectGlobLines(proc.stdout_data, hit_cap);
    if (hit_cap && !stop.stop_requested()) {
      std::vector<std::string> sorted_argv = argv;
      sorted_argv.insert(sorted_argv.begin() + 1, "--sort=path");
      DirectProcOutput sorted_proc = runRipgrepWin32(rg_path, workspace_root, sorted_argv, stop);
      if (sorted_proc.spawned && !stop.stop_requested()) {
        bool sorted_cap = false;
        auto sorted_out = collectGlobLines(sorted_proc.stdout_data, sorted_cap);
        if (!sorted_out.empty() || sorted_proc.exit_code != 2) {
          out = std::move(sorted_out);
          proc = std::move(sorted_proc);
        }
      }
    } else if (!hit_cap) {
      std::sort(out.begin(), out.end(), [](const agent::SearchMatch& a, const agent::SearchMatch& b) {
        return a.path < b.path;
      });
    }
    if (proc.exit_code == 2 && out.empty()) {
      std::string err = utf::normalizePipeBytesToUtf8(proc.stderr_data);
      while (!err.empty() && (err.back() == '\r' || err.back() == '\n')) err.pop_back();
      if (err.empty()) err = "ripgrep search failed";
      return Error::make(ErrorDomain::Tool, "SEARCH_FAILED", std::move(err));
    }
    return out;
  }

  std::istringstream iss(proc.stdout_data);
  std::string line;
  while (out.size() < req.max_results && std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    nlohmann::json rec = nlohmann::json::parse(line, nullptr, false);
    if (!rec.is_object() || rec.value("type", std::string{}) != "match") continue;
    if (!rec.contains("data") || !rec["data"].is_object()) continue;
    const auto& data = rec["data"];
    if (!data.contains("path") || !data["path"].is_object()) continue;
    std::string p = data["path"].value("text", std::string{});
    if (p.empty()) continue;
    std::replace(p.begin(), p.end(), '\\', '/');
    while (p.starts_with("./")) p.erase(0, 2);
    const int line_no = data.value("line_number", 0);
    std::string snippet;
    if (data.contains("lines") && data["lines"].is_object()) {
      const auto& lobj = data["lines"];
      if (lobj.contains("text") && lobj["text"].is_string()) {
        snippet = lobj["text"].get<std::string>();
        while (!snippet.empty() && (snippet.back() == '\n' || snippet.back() == '\r')) snippet.pop_back();
        if (snippet.size() > kMaxSingleLineDisplayBytes) {
          snippet = utf::capUtf8Prefix(snippet, kMaxSingleLineDisplayBytes) + "…";
        }
      } else if (lobj.contains("bytes")) {
        snippet = "(line is not valid UTF-8)";
      }
    }
    out.push_back(agent::SearchMatch{std::move(p), line_no, std::move(snippet)});
  }
  // ripgrep 遇到个别无权限路径返回退出码 2 时，保留 stdout 已产出的全部匹配结果
  if (proc.exit_code == 2 && out.empty()) {
    std::string err = utf::normalizePipeBytesToUtf8(proc.stderr_data);
    while (!err.empty() && (err.back() == '\r' || err.back() == '\n')) err.pop_back();
    if (err.empty()) err = "ripgrep search failed";
    const bool looks_regex = err.find("regex") != std::string::npos || err.find("syntax") != std::string::npos;
    return Error::make(ErrorDomain::Tool, looks_regex ? "INVALID_REGEX" : "SEARCH_FAILED", std::move(err));
  }
  return out;
#endif
}

bool isLikelyBinaryStream(std::ifstream& in) {
  char probe[kBinaryProbeBytes];
  in.read(probe, static_cast<std::streamsize>(sizeof(probe)));
  const std::streamsize got = in.gcount();
  const bool has_nul = (got > 0 && std::memchr(probe, '\0', static_cast<size_t>(got)) != nullptr);
  in.clear();
  in.seekg(0, std::ios::beg);
  return has_nul;
}

}  // namespace

Result<std::vector<agent::SearchMatch>> searchLocalFiles(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& resolved_target,
    const agent::SearchRequest& req,
    std::stop_token stop) {
  // 1) 优先走宿主机 ripgrep 直连快速通道
  if (auto rg_res = trySearchWithRipgrep(workspace_root, resolved_target, req, stop); rg_res.has_value()) {
    return std::move(*rg_res);
  }

  // 2) 内置引擎：预校验正则语法（即使 0 个文件也立即反馈语法错误）
  const bool use_regex_engine = !req.is_glob && req.use_regex && hasRegexMetacharacters(req.pattern);
  LreRegexRunner main_regex;
  if (use_regex_engine) {
    auto rc = main_regex.compile(req.pattern, req.case_sensitive, &stop);
    if (!rc) return rc.error();
  }

  struct CandidateFile {
    std::filesystem::path abs_path;
    std::string display_path;
    int64_t mtime_ticks = 0;
  };

  std::error_code ec;
  const bool target_is_file = std::filesystem::is_regular_file(resolved_target, ec);
  const std::filesystem::path base_dir = target_is_file ? resolved_target.parent_path() : resolved_target;
  const bool target_in_root = isWithinDir(resolved_target, workspace_root);
  GitIgnoreFilter ignore_filter(target_in_root ? workspace_root : base_dir);
  if (target_in_root) {
    // 预加载从工作区根到目标目录沿途各层 .gitignore，确保子目录检索同样生效
    const auto rel_chain = std::filesystem::relative(base_dir, workspace_root, ec);
    if (!ec && !rel_chain.empty() && rel_chain != ".") {
      std::filesystem::path cur_dir = workspace_root;
      std::string cur_rel;
      for (const auto& part : rel_chain) {
        cur_dir /= part;
        if (!cur_rel.empty()) cur_rel.push_back('/');
        cur_rel += utf::wideToUtf8(part.wstring());
        ignore_filter.enterDirectory(cur_dir, cur_rel);
      }
    }
  }

  std::vector<CandidateFile> candidates;
  if (target_is_file) {
    std::string disp = formatDisplayPath(resolved_target, workspace_root);
    const auto ftime = std::filesystem::last_write_time(resolved_target, ec);
    candidates.push_back({resolved_target, std::move(disp),
                          ec ? 0 : static_cast<int64_t>(ftime.time_since_epoch().count())});
  } else {
    auto opts = std::filesystem::directory_options::skip_permission_denied;
    std::filesystem::recursive_directory_iterator it(resolved_target, opts, ec);
    std::filesystem::recursive_directory_iterator end;

    const auto fallback_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (; it != end; it.increment(ec)) {
      if (stop.stop_requested() || std::chrono::steady_clock::now() >= fallback_deadline) break;
      if (ec) {
        ec.clear();
        continue;
      }

      const std::string name = utf::wideToUtf8(it->path().filename().wstring());
      const std::string match_rel = formatRelativeToBase(it->path(), base_dir);
      const std::string disp_rel = formatDisplayPath(it->path(), workspace_root);
      const std::string& ignore_rel = target_in_root ? disp_rel : match_rel;

      if (it->is_directory(ec)) {
        if (isVcsOrHeavyExcludedDir(name) || ignore_filter.isIgnored(ignore_rel, true)) {
          it.disable_recursion_pending();
        } else {
          ignore_filter.enterDirectory(it->path(), ignore_rel);
        }
        continue;
      }
      if (!it->is_regular_file(ec)) continue;
      if (ignore_filter.isIgnored(ignore_rel, false)) continue;

      if (req.is_glob) {
        if (matchExtendedGlob(req.pattern, match_rel) ||
            (target_in_root && matchExtendedGlob(req.pattern, disp_rel))) {
          const auto ftime = it->last_write_time(ec);
          candidates.push_back({it->path(), disp_rel,
                                ec ? 0 : static_cast<int64_t>(ftime.time_since_epoch().count())});
        }
        continue;
      }

      if (!req.file_glob.empty() &&
          !matchExtendedGlob(req.file_glob, match_rel) &&
          !(target_in_root && matchExtendedGlob(req.file_glob, disp_rel))) {
        continue;
      }
      candidates.push_back({it->path(), disp_rel, 0});
    }
  }

  // Glob 模式：按最近修改时间降序输出（最近活跃文件优先）
  if (req.is_glob) {
    std::sort(candidates.begin(), candidates.end(), [](const CandidateFile& a, const CandidateFile& b) {
      if (a.mtime_ticks != b.mtime_ticks) return a.mtime_ticks > b.mtime_ticks;
      return a.display_path < b.display_path;
    });
    std::vector<agent::SearchMatch> out;
    const size_t cap = std::min(req.max_results, candidates.size());
    out.reserve(cap);
    for (size_t i = 0; i < cap; ++i) {
      out.push_back(agent::SearchMatch{std::move(candidates[i].display_path), 0, {}});
    }
    return out;
  }

  // Grep 模式：按路径确定性排序后并行分片扫描
  std::sort(candidates.begin(), candidates.end(),
            [](const CandidateFile& a, const CandidateFile& b) { return a.display_path < b.display_path; });

  const size_t n_files = candidates.size();
  if (n_files == 0) return std::vector<agent::SearchMatch>{};

  const size_t worker_cnt = (n_files < 32)
                                ? 1
                                : std::min<size_t>(std::max<size_t>(1, std::thread::hardware_concurrency()), 8);
  std::vector<std::vector<agent::SearchMatch>> per_file(n_files);
  std::atomic<size_t> next_file{0};
  std::atomic<size_t> approx_matches{0};

  const auto scan_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  auto scanWithRunner = [&](LreRegexRunner* runner) {
    auto lineMatches = [&](std::string_view text) -> bool {
      if (!use_regex_engine) return containsCaseFold(text, req.pattern, req.case_sensitive);
      return runner && runner->search(text);
    };

    while (!stop.stop_requested() && std::chrono::steady_clock::now() < scan_deadline) {
      if (approx_matches.load(std::memory_order_relaxed) >= req.max_results) break;
      const size_t idx = next_file.fetch_add(1, std::memory_order_relaxed);
      if (idx >= n_files) break;

      const auto& cf = candidates[idx];
      std::error_code fsz_ec;
      // 跳过超过 32 MiB 的超大单文件，防止无换行压缩/二进制文件在 std::getline 时 OOM 卡死
      if (std::filesystem::file_size(compat::toNativeLongPath(cf.abs_path), fsz_ec) > 32u * 1024u * 1024u && !fsz_ec) {
        continue;
      }
      std::ifstream in(compat::toNativeLongPath(cf.abs_path), std::ios::binary);
      if (!in.is_open()) continue;
      if (isLikelyBinaryStream(in)) continue;

      if (req.context_lines <= 0) {
        std::string line;
        int line_no = 0;
        while (!stop.stop_requested() && std::getline(in, line)) {
          ++line_no;
          if (!line.empty() && line.back() == '\r') line.pop_back();
          if (lineMatches(line)) {
            if (line.size() > kMaxSingleLineDisplayBytes) {
              line = utf::capUtf8Prefix(line, kMaxSingleLineDisplayBytes) + "…";
            }
            per_file[idx].push_back(agent::SearchMatch{cf.display_path, line_no, std::move(line)});
            if (approx_matches.fetch_add(1, std::memory_order_relaxed) + 1 >= req.max_results) break;
          }
        }
      } else {
        std::error_code sz_ec;
        if (std::filesystem::file_size(compat::toNativeLongPath(cf.abs_path), sz_ec) > kMaxContextFileBytes) {
          continue;
        }
        std::vector<std::string> all_lines;
        std::string line;
        while (!stop.stop_requested() && std::getline(in, line)) {
          if (!line.empty() && line.back() == '\r') line.pop_back();
          all_lines.push_back(std::move(line));
        }
        const int ctx = std::min(req.context_lines, 10);
        for (size_t li = 0; li < all_lines.size() && !stop.stop_requested(); ++li) {
          if (!lineMatches(all_lines[li])) continue;
          const size_t from = (li > static_cast<size_t>(ctx)) ? (li - static_cast<size_t>(ctx)) : 0;
          const size_t to = std::min(all_lines.size() - 1, li + static_cast<size_t>(ctx));
          std::ostringstream block;
          for (size_t k = from; k <= to; ++k) {
            if (k > from) block << "\n  ";
            const std::string& row = all_lines[k];
            block << (k + 1) << (k == li ? ": " : "- ")
                  << (row.size() > 500 ? (utf::capUtf8Prefix(row, 500) + "…") : row);
          }
          per_file[idx].push_back(agent::SearchMatch{cf.display_path, static_cast<int>(li + 1), block.str()});
          if (approx_matches.fetch_add(1, std::memory_order_relaxed) + 1 >= req.max_results) break;
        }
      }
    }
  };

  if (worker_cnt == 1) {
    scanWithRunner(use_regex_engine ? &main_regex : nullptr);
  } else {
    std::vector<std::thread> threads;
    threads.reserve(worker_cnt);
    for (size_t w = 0; w < worker_cnt; ++w) {
      threads.emplace_back([&]() {
        if (!use_regex_engine) {
          scanWithRunner(nullptr);
          return;
        }
        LreRegexRunner local_runner;
        if (local_runner.compile(req.pattern, req.case_sensitive, &stop).ok()) {
          scanWithRunner(&local_runner);
        }
      });
    }
    for (auto& t : threads) {
      if (t.joinable()) t.join();
    }
  }

  std::vector<agent::SearchMatch> matches;
  matches.reserve(std::min(req.max_results, approx_matches.load() + 8));
  for (auto& bucket : per_file) {
    for (auto& m : bucket) {
      if (matches.size() >= req.max_results) break;
      matches.push_back(std::move(m));
    }
    if (matches.size() >= req.max_results) break;
  }
  return matches;
}

}  // namespace dsh::exec
