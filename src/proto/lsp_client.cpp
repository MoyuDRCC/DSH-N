#include "proto/lsp_client.h"

#include "base/utf.h"
#include "compat/paths.h"
#include "agent/execution_world.h"
#include "exec/runtime/child_environment.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace dsh::proto {

std::string LspFramer::encodeFrame(const nlohmann::json& msg) {
  const std::string body = msg.dump();
  return "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

std::vector<nlohmann::json> LspFramer::feed(std::string_view bytes) {
  std::vector<nlohmann::json> out;
  buf_.append(bytes);

  while (true) {
    const size_t sep = buf_.find("\r\n\r\n");
    if (sep == std::string::npos) break;

    size_t content_len = 0;
    bool found_len = false;
    size_t pos = 0;
    while (pos < sep) {
      size_t end = buf_.find("\r\n", pos);
      if (end == std::string::npos || end > sep) end = sep;
      std::string_view line(buf_.data() + pos, end - pos);
      if (line.size() > 15 &&
          (line.starts_with("Content-Length:") || line.starts_with("content-length:"))) {
        std::string_view v = line.substr(15);
        while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
        content_len = static_cast<size_t>(std::strtoull(std::string(v).c_str(), nullptr, 10));
        found_len = true;
      }
      pos = end + 2;
    }

    const size_t body_start = sep + 4;
    if (!found_len || buf_.size() < body_start + content_len) {
      break;
    }

    const std::string body = buf_.substr(body_start, content_len);
    buf_.erase(0, body_start + content_len);
    try {
      out.push_back(nlohmann::json::parse(body));
    } catch (...) {
    }
  }
  return out;
}

std::vector<LspDiagnostic> LspFramer::parsePublishDiagnostics(const nlohmann::json& notification) {
  std::vector<LspDiagnostic> out;
  if (!notification.is_object() ||
      !notification.contains("method") ||
      notification["method"] != "textDocument/publishDiagnostics" ||
      !notification.contains("params") || !notification["params"].is_object()) {
    return out;
  }
  const auto& params = notification["params"];
  const std::string uri = (params.contains("uri") && params["uri"].is_string())
                              ? params["uri"].get<std::string>()
                              : "";
  if (!params.contains("diagnostics") || !params["diagnostics"].is_array()) return out;

  for (const auto& d : params["diagnostics"]) {
    if (!d.is_object()) continue;
    LspDiagnostic diag;
    diag.uri = uri;
    diag.severity = (d.contains("severity") && d["severity"].is_number_integer()) ? d["severity"].get<int>() : 1;
    if (d.contains("source") && d["source"].is_string()) diag.source = d["source"].get<std::string>();
    if (d.contains("message") && d["message"].is_string()) diag.message = d["message"].get<std::string>();
    if (d.contains("range") && d["range"].is_object() && d["range"].contains("start")) {
      const auto& st = d["range"]["start"];
      if (st.is_object()) {
        diag.line = st.value("line", 0);
        diag.character = st.value("character", 0);
      }
    }
    out.push_back(std::move(diag));
  }
  return out;
}

// ---- StdioLspSessionManager ----

namespace {

std::string findExecutableOnPath(std::string_view cmd_name) {
#ifdef _WIN32
  std::wstring wname = utf::utf8ToWide(cmd_name);
  wchar_t buf[MAX_PATH * 2]{};
  for (const wchar_t* ext : {L"", L".exe", L".cmd"}) {
    std::wstring q = wname + ext;
    const DWORD n = SearchPathW(nullptr, q.c_str(), nullptr, MAX_PATH * 2, buf, nullptr);
    if (n > 0 && n < MAX_PATH * 2) return utf::wideToUtf8(std::wstring_view(buf, n));
  }
  return {};
#else
  const char* path_env = std::getenv("PATH");
  if (!path_env) return {};
  std::string_view sv(path_env);
  size_t pos = 0;
  while (pos < sv.size()) {
    size_t next = sv.find(':', pos);
    if (next == std::string_view::npos) next = sv.size();
    std::string c(sv.substr(pos, next - pos));
    if (!c.empty()) {
      if (c.back() != '/') c.push_back('/');
      c.append(cmd_name);
      if (::access(c.c_str(), X_OK) == 0) return c;
    }
    pos = next + 1;
  }
  return {};
#endif
}

std::optional<LspServerSpec> resolveDefaultServerSpec(const std::string& lang) {
  if (lang == "cpp" || lang == "c") {
    if (auto bin = findExecutableOnPath("clangd"); !bin.empty()) {
      return LspServerSpec{lang, std::move(bin), {"--background-index=false", "--log=error"}};
    }
  } else if (lang == "typescript" || lang == "javascript") {
    if (auto bin = findExecutableOnPath("typescript-language-server"); !bin.empty()) {
      return LspServerSpec{lang, std::move(bin), {"--stdio"}};
    }
  } else if (lang == "python") {
    if (auto bin = findExecutableOnPath("pyright-langserver"); !bin.empty()) {
      return LspServerSpec{lang, std::move(bin), {"--stdio"}};
    }
    if (auto bin = findExecutableOnPath("pylsp"); !bin.empty()) {
      return LspServerSpec{lang, std::move(bin), {}};
    }
  } else if (lang == "go") {
    if (auto bin = findExecutableOnPath("gopls"); !bin.empty()) {
      return LspServerSpec{lang, std::move(bin), {"serve"}};
    }
  } else if (lang == "rust") {
    if (auto bin = findExecutableOnPath("rust-analyzer"); !bin.empty()) {
      return LspServerSpec{lang, std::move(bin), {}};
    }
  }
  return std::nullopt;
}

#ifdef _WIN32
std::wstring quoteWinArgLsp(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring_view::npos) return std::wstring(arg);
  std::wstring out = L"\"";
  for (wchar_t c : arg) {
    if (c == L'"') out += L"\\\"";
    else out.push_back(c);
  }
  out.push_back(L'"');
  return out;
}
#endif

}  // namespace

struct StdioLspSessionManager::ServerInstance {
  std::mutex io_mu;
  LspFramer framer;
  int64_t next_id = 1;
  bool initialized = false;
  std::unordered_map<std::string, std::pair<int, uint64_t>> opened_docs;  // uri -> (version, hash)
#ifdef _WIN32
  HANDLE job = nullptr;
  HANDLE process = nullptr;
  HANDLE stdin_wr = nullptr;
  HANDLE stdout_rd = nullptr;
#else
  pid_t pid = -1;
  int stdin_fd = -1;
  int stdout_fd = -1;
#endif

  ~ServerInstance() { close(); }

  void close() {
#ifdef _WIN32
    if (stdin_wr) { CloseHandle(stdin_wr); stdin_wr = nullptr; }
    if (stdout_rd) { CloseHandle(stdout_rd); stdout_rd = nullptr; }
    if (job) { TerminateJobObject(job, 0); CloseHandle(job); job = nullptr; }
    if (process) { CloseHandle(process); process = nullptr; }
#else
    if (stdin_fd >= 0) { ::close(stdin_fd); stdin_fd = -1; }
    if (stdout_fd >= 0) { ::close(stdout_fd); stdout_fd = -1; }
    if (pid > 0) {
      ::kill(pid, SIGTERM);
      int st = 0;
      ::waitpid(pid, &st, 0);
      pid = -1;
    }
#endif
  }

  Result<void> writeRaw(const std::string& data) {
#ifdef _WIN32
    size_t sent = 0;
    while (sent < data.size()) {
      DWORD written = 0;
      if (!WriteFile(stdin_wr, data.data() + sent, static_cast<DWORD>(data.size() - sent), &written, nullptr) || written == 0) {
        return Error::make(ErrorDomain::Io, "LSP_WRITE_FAILED", "Failed writing to LSP server stdin");
      }
      sent += written;
    }
    return Result<void>::success();
#else
    size_t sent = 0;
    while (sent < data.size()) {
      const ssize_t n = ::write(stdin_fd, data.data() + sent, data.size() - sent);
      if (n <= 0) return Error::make(ErrorDomain::Io, "LSP_WRITE_FAILED", "Failed writing to LSP server stdin");
      sent += static_cast<size_t>(n);
    }
    return Result<void>::success();
#endif
  }

  Result<nlohmann::json> sendRequest(std::string_view method,
                                     const nlohmann::json& params,
                                     int64_t timeout_ms,
                                     std::stop_token stop) {
    const int64_t req_id = next_id++;
    nlohmann::json msg = {
        {"jsonrpc", "2.0"},
        {"id", req_id},
        {"method", std::string(method)},
        {"params", params},
    };
    auto wr = writeRaw(LspFramer::encodeFrame(msg));
    if (!wr) return wr.error();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    while (std::chrono::steady_clock::now() < deadline) {
      if (stop.stop_requested()) {
        (void)sendNotification("$/cancelRequest", {{"id", req_id}});
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "LSP request cancelled");
      }
#ifdef _WIN32
      DWORD avail = 0;
      if (!PeekNamedPipe(stdout_rd, nullptr, 0, nullptr, &avail, nullptr)) {
        return Error::make(ErrorDomain::Io, "LSP_EOF", "LSP server closed stdout pipe");
      }
      if (avail == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      DWORD n = 0;
      if (!ReadFile(stdout_rd, buf, static_cast<DWORD>(std::min<size_t>(sizeof(buf), avail)), &n, nullptr) || n == 0) {
        return Error::make(ErrorDomain::Io, "LSP_READ_FAILED", "Failed reading LSP stdout");
      }
      auto frames = framer.feed(std::string_view(buf, n));
#else
      struct pollfd pfd{stdout_fd, POLLIN, 0};
      const int pr = ::poll(&pfd, 1, 20);
      if (pr <= 0) continue;
      const ssize_t n = ::read(stdout_fd, buf, sizeof(buf));
      if (n <= 0) return Error::make(ErrorDomain::Io, "LSP_EOF", "LSP server closed stdout");
      auto frames = framer.feed(std::string_view(buf, static_cast<size_t>(n)));
#endif
      std::optional<Result<nlohmann::json>> matched_res;
      for (auto& f : frames) {
        if (!f.is_object() || !f.contains("id") || (!f["id"].is_number() && !f["id"].is_string())) continue;
        // 响应语言服务端反向发起的 JSON-RPC 请求：已知方法返回规范结果，未知方法（含 workspace/applyEdit）按 JSON-RPC 2.0 返回 -32601
        if (f.contains("method") && f["method"].is_string()) {
          const std::string srv_method = f["method"].get<std::string>();
          nlohmann::json reply = {
              {"jsonrpc", "2.0"},
              {"id", f["id"]},
          };
          if (srv_method == "workspace/configuration") {
            nlohmann::json arr = nlohmann::json::array();
            if (f.contains("params") && f["params"].is_object() &&
                f["params"].contains("items") && f["params"]["items"].is_array()) {
              for (size_t i = 0; i < f["params"]["items"].size(); ++i) arr.push_back(nullptr);
            }
            reply["result"] = std::move(arr);
          } else if (srv_method == "window/workDoneProgress/create" ||
                     srv_method == "client/registerCapability" ||
                     srv_method == "client/unregisterCapability") {
            reply["result"] = nullptr;
          } else {
            reply["error"] = {
                {"code", -32601},
                {"message", "Method not found: " + srv_method},
            };
          }
          (void)writeRaw(LspFramer::encodeFrame(reply));
          continue;
        }
        if (!matched_res.has_value() && f["id"].is_number_integer() && f["id"].get<int64_t>() == req_id) {
          if (f.contains("error") && f["error"].is_object()) {
            const auto& err = f["error"];
            const std::string emsg =
                (err.contains("message") && err["message"].is_string())
                    ? err["message"].get<std::string>()
                    : std::string{"LSP error"};
            matched_res = Error::make(ErrorDomain::Tool, "LSP_RPC_ERROR", emsg);
          } else {
            matched_res = f.contains("result") ? f["result"] : nlohmann::json(nullptr);
          }
        }
      }
      if (matched_res.has_value()) return std::move(*matched_res);
    }
    return Error::make(ErrorDomain::Tool, "LSP_TIMEOUT",
                       "LSP server timed out on " + std::string(method));
  }

  Result<void> sendNotification(std::string_view method, const nlohmann::json& params) {
    nlohmann::json msg = {
        {"jsonrpc", "2.0"},
        {"method", std::string(method)},
        {"params", params},
    };
    return writeRaw(LspFramer::encodeFrame(msg));
  }
};

StdioLspSessionManager::StdioLspSessionManager() = default;

StdioLspSessionManager::~StdioLspSessionManager() {
  shutdownAll();
}

void StdioLspSessionManager::setServerOverride(std::string language_id, LspServerSpec spec) {
  std::scoped_lock lk(mu_);
  overrides_[std::move(language_id)] = std::move(spec);
}

void StdioLspSessionManager::shutdownAll() {
  std::unordered_map<std::string, std::shared_ptr<ServerInstance>> copy;
  {
    std::scoped_lock lk(mu_);
    copy.swap(instances_);
  }
  for (auto& [_, inst] : copy) {
    if (inst) inst->close();
  }
}

std::string StdioLspSessionManager::detectLanguageId(const std::filesystem::path& file_path) {
  std::string ext = utf::wideToUtf8(file_path.extension().wstring());
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".hpp" || ext == ".hh" || ext == ".hxx" || ext == ".h") {
    return "cpp";
  }
  if (ext == ".c") return "c";
  if (ext == ".ts" || ext == ".tsx") return "typescript";
  if (ext == ".js" || ext == ".jsx" || ext == ".mjs") return "javascript";
  if (ext == ".py") return "python";
  if (ext == ".go") return "go";
  if (ext == ".rs") return "rust";
  return {};
}

std::string StdioLspSessionManager::pathToFileUri(const std::filesystem::path& abs_path) {
  std::string s = utf::wideToUtf8(abs_path.lexically_normal().wstring());
  for (char& c : s) {
    if (c == '\\') c = '/';
  }
  std::string encoded;
  encoded.reserve(s.size() + 16);
  for (unsigned char ch : s) {
    if (std::isalnum(ch) || ch == '/' || ch == '-' || ch == '_' || ch == '.' || ch == ':') {
      encoded.push_back(static_cast<char>(ch));
    } else {
      static constexpr char kHex[] = "0123456789ABCDEF";
      encoded.push_back('%');
      encoded.push_back(kHex[ch >> 4]);
      encoded.push_back(kHex[ch & 0x0Fu]);
    }
  }
  if (!encoded.starts_with("/")) {
    return "file:///" + encoded;
  }
  return "file://" + encoded;
}

std::string StdioLspSessionManager::fileUriToDisplayPath(std::string_view uri,
                                                         const std::filesystem::path& workspace_root) {
  std::string_view p = uri;
  if (p.starts_with("file:///")) {
#ifdef _WIN32
    p.remove_prefix(8);
#else
    p.remove_prefix(7);
#endif
  } else if (p.starts_with("file://")) {
    p.remove_prefix(7);
  }
  std::string decoded;
  for (size_t i = 0; i < p.size(); ++i) {
    if (p[i] == '%' && i + 2 < p.size()) {
      char hex[3]{p[i + 1], p[i + 2], 0};
      decoded.push_back(static_cast<char>(std::strtoul(hex, nullptr, 16)));
      i += 2;
    } else {
      decoded.push_back(p[i]);
    }
  }
  std::string ws = utf::wideToUtf8(workspace_root.lexically_normal().wstring());
  for (char& c : ws) {
    if (c == '\\') c = '/';
  }
  while (ws.size() > 1 && ws.back() == '/') ws.pop_back();
  if (!ws.empty() && decoded.size() > ws.size() + 1) {
    bool match = true;
    for (size_t i = 0; i < ws.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(decoded[i])) !=
          std::tolower(static_cast<unsigned char>(ws[i]))) {
        match = false;
        break;
      }
    }
    if (match && decoded[ws.size()] == '/') {
      return decoded.substr(ws.size() + 1);
    }
  }
  return decoded;
}

Result<std::shared_ptr<StdioLspSessionManager::ServerInstance>> StdioLspSessionManager::getOrStartServer(
    const std::filesystem::path& workspace_root,
    const std::string& language_id,
    std::stop_token stop) {
  const std::string ws_u8 = utf::wideToUtf8(workspace_root.lexically_normal().wstring());
  const std::string key = language_id + "@" + ws_u8;

  std::optional<LspServerSpec> spec;
  {
    std::scoped_lock lk(mu_);
    auto it = instances_.find(key);
    if (it != instances_.end() && it->second) {
      return it->second;
    }
    auto oit = overrides_.find(language_id);
    if (oit != overrides_.end()) {
      spec = oit->second;
    }
  }
  if (!spec) {
    spec = resolveDefaultServerSpec(language_id);
  }
  if (!spec || spec->command.empty()) {
    return Error::make(ErrorDomain::Tool, "LSP_SERVER_NOT_INSTALLED",
                       "No language server found on PATH for '" + language_id +
                           "' (install clangd / typescript-language-server / pyright-langserver / gopls / rust-analyzer).");
  }

  auto inst = std::make_shared<ServerInstance>();
#ifdef _WIN32
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
  }
  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE in_rd = nullptr, in_wr = nullptr, out_rd = nullptr, out_wr = nullptr;
  if (!CreatePipe(&in_rd, &in_wr, &sa, 0) || !CreatePipe(&out_rd, &out_wr, &sa, 0)) {
    if (in_rd) CloseHandle(in_rd);
    if (in_wr) CloseHandle(in_wr);
    if (out_rd) CloseHandle(out_rd);
    if (out_wr) CloseHandle(out_wr);
    if (job) CloseHandle(job);
    return Error::make(ErrorDomain::Io, "LSP_PIPE_FAILED", "CreatePipe failed for LSP server");
  }
  SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul_err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = in_rd;
  si.hStdOutput = out_wr;
  si.hStdError = (nul_err != INVALID_HANDLE_VALUE) ? nul_err : out_wr;

  std::wstring cmdline = quoteWinArgLsp(utf::utf8ToWide(spec->command));
  for (const auto& a : spec->args) {
    cmdline.push_back(L' ');
    cmdline += quoteWinArgLsp(utf::utf8ToWide(a));
  }
  const std::wstring w_cwd = workspace_root.wstring();
  PROCESS_INFORMATION pi{};
  // 统一 ChildEnvironment：语言服务器不继承宿主敏感变量。
  std::vector<wchar_t> env_block = exec::buildChildEnvironmentBlock({});
  const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                                 env_block.data(), w_cwd.c_str(), &si, &pi);
  CloseHandle(in_rd);
  CloseHandle(out_wr);
  if (nul_err != INVALID_HANDLE_VALUE) CloseHandle(nul_err);

  if (!ok) {
    CloseHandle(in_wr);
    CloseHandle(out_rd);
    if (job) CloseHandle(job);
    return Error::make(ErrorDomain::Io, "LSP_SPAWN_FAILED",
                       "Failed to launch LSP server: " + spec->command);
  }
  if (job) AssignProcessToJobObject(job, pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);

  inst->job = job;
  inst->process = pi.hProcess;
  inst->stdin_wr = in_wr;
  inst->stdout_rd = out_rd;
#else
  int in_p[2]{-1, -1}, out_p[2]{-1, -1};
  if (::pipe(in_p) != 0 || ::pipe(out_p) != 0) {
    return Error::make(ErrorDomain::Io, "LSP_PIPE_FAILED", "pipe() failed");
  }
  // 统一 ChildEnvironment：fork 前算好净化后的环境与需要移除的宿主变量名。
  const exec::ChildEnvEntries sanitized_env = exec::buildChildEnvironment({});
  std::vector<std::string> ambient_env_names;
  for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
    const std::string_view entry(*e);
    const size_t eq = entry.find('=');
    if (eq != std::string_view::npos && eq > 0) ambient_env_names.emplace_back(entry.substr(0, eq));
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    for (const auto& name : ambient_env_names) ::unsetenv(name.c_str());
    for (const auto& [k, v] : sanitized_env) ::setenv(k.c_str(), v.c_str(), 1);
    ::dup2(in_p[0], STDIN_FILENO);
    ::dup2(out_p[1], STDOUT_FILENO);
    const int dev_null = ::open("/dev/null", O_WRONLY);
    if (dev_null >= 0) { ::dup2(dev_null, STDERR_FILENO); ::close(dev_null); }
    ::close(in_p[0]); ::close(in_p[1]);
    ::close(out_p[0]); ::close(out_p[1]);
    (void)::chdir(ws_u8.c_str());
    std::vector<char*> argv_c;
    argv_c.push_back(spec->command.data());
    for (auto& a : spec->args) argv_c.push_back(a.data());
    argv_c.push_back(nullptr);
    ::execvp(spec->command.c_str(), argv_c.data());
    _exit(127);
  }
  ::close(in_p[0]);
  ::close(out_p[1]);
  inst->pid = pid;
  inst->stdin_fd = in_p[1];
  inst->stdout_fd = out_p[0];
#endif

  {
    std::scoped_lock io_lk(inst->io_mu);
    const std::string root_uri = pathToFileUri(workspace_root);
    nlohmann::json init_params = {
        {"processId", nullptr},
        {"rootUri", root_uri},
        {"capabilities", {{"textDocument", {{"synchronization", {{"didSave", true}}},
                                            {"hover", {{"contentFormat", nlohmann::json::array({"markdown", "plaintext"})}}}}}}},
    };
    auto init_res = inst->sendRequest("initialize", init_params, 20'000, stop);
    if (!init_res) return init_res.error();
    auto notif_res = inst->sendNotification("initialized", nlohmann::json::object());
    if (!notif_res) return notif_res.error();
    inst->initialized = true;
  }

  std::scoped_lock lk(mu_);
  instances_[key] = inst;
  return inst;
}

Result<std::string> StdioLspSessionManager::query(std::string_view operation,
                                                  const std::filesystem::path& workspace_root,
                                                  const std::filesystem::path& file_path,
                                                  int line_1based,
                                                  int character_1based,
                                                  std::stop_token stop) {
  const std::string lang = detectLanguageId(file_path);
  if (lang.empty()) {
    return Error::make(ErrorDomain::Tool, "LSP_UNSUPPORTED_FILE",
                       "Unsupported file extension for LSP navigation: " + utf::wideToUtf8(file_path.wstring()));
  }

  std::ifstream fin(compat::toNativeLongPath(file_path), std::ios::binary);
  if (!fin.is_open()) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND",
                       "Cannot open target file for LSP: " + utf::wideToUtf8(file_path.wstring()));
  }
  std::ostringstream fss;
  fss << fin.rdbuf();
  const std::string content = fss.str();

  uint64_t fnv = 14695981039346656037ull;
  for (unsigned char b : content) {
    fnv ^= b;
    fnv *= 1099511628211ull;
  }

  auto srv_res = getOrStartServer(workspace_root, lang, stop);
  if (!srv_res) return srv_res.error();
  auto srv = srv_res.value();

  std::scoped_lock io_lk(srv->io_mu);
  const std::string file_uri = pathToFileUri(file_path);
  auto dit = srv->opened_docs.find(file_uri);
  if (dit == srv->opened_docs.end()) {
    srv->opened_docs[file_uri] = {1, fnv};
    (void)srv->sendNotification("textDocument/didOpen", {
        {"textDocument", {{"uri", file_uri}, {"languageId", lang}, {"version", 1}, {"text", content}}},
    });
  } else if (dit->second.second != fnv) {
    const int ver = ++dit->second.first;
    dit->second.second = fnv;
    (void)srv->sendNotification("textDocument/didChange", {
        {"textDocument", {{"uri", file_uri}, {"version", ver}}},
        {"contentChanges", nlohmann::json::array({{{"text", content}}})},
    });
  }

  const int lsp_line = std::max(0, line_1based - 1);
  // 将 1-based Unicode 字符列号转换为 LSP 协议要求的 UTF-16 代码单元偏移（兼容中文与辅助平面字符）
  int lsp_char = 0;
  {
    const int target_cp = std::max(0, character_1based - 1);
    size_t pos = 0;
    int cur_line = 0;
    while (pos < content.size() && cur_line < lsp_line) {
      if (content[pos++] == '\n') ++cur_line;
    }
    int cp_idx = 0;
    while (pos < content.size() && content[pos] != '\n' && content[pos] != '\r' && cp_idx < target_cp) {
      const unsigned char c = static_cast<unsigned char>(content[pos]);
      size_t step = 1;
      if ((c & 0x80u) == 0u) step = 1;
      else if ((c & 0xE0u) == 0xC0u) step = 2;
      else if ((c & 0xF0u) == 0xE0u) step = 3;
      else if ((c & 0xF8u) == 0xF0u) step = 4;
      pos = std::min(content.size(), pos + step);
      lsp_char += (step == 4) ? 2 : 1;
      ++cp_idx;
    }
  }
  nlohmann::json pos_params = {
      {"textDocument", {{"uri", file_uri}}},
      {"position", {{"line", lsp_line}, {"character", lsp_char}}},
  };

  std::string rpc_method;
  if (operation == "goToDefinition") {
    rpc_method = "textDocument/definition";
  } else if (operation == "findReferences") {
    rpc_method = "textDocument/references";
    pos_params["context"] = {{"includeDeclaration", true}};
  } else if (operation == "goToImplementation") {
    rpc_method = "textDocument/implementation";
  } else if (operation == "hover") {
    rpc_method = "textDocument/hover";
  } else {
    return Error::make(ErrorDomain::Tool, "INVALID_LSP_OPERATION",
                       "Unsupported LSP operation: " + std::string(operation));
  }

  auto rpc_res = srv->sendRequest(rpc_method, pos_params, 25'000, stop);
  if (!rpc_res) {
    if (rpc_res.error().code == "LSP_EOF" || rpc_res.error().code == "LSP_WRITE_FAILED" ||
        rpc_res.error().code == "LSP_READ_FAILED") {
      const std::string ws_u8 = utf::wideToUtf8(workspace_root.lexically_normal().wstring());
      std::scoped_lock lk(mu_);
      instances_.erase(lang + "@" + ws_u8);
    }
    return rpc_res.error();
  }
  const auto& val = rpc_res.value();

  if (operation == "hover") {
    if (val.is_null() || !val.is_object() || !val.contains("contents")) {
      return std::string("(no hover information at cursor)");
    }
    const auto& c = val["contents"];
    if (c.is_string()) return c.get<std::string>();
    if (c.is_object() && c.contains("value") && c["value"].is_string()) return c["value"].get<std::string>();
    if (c.is_array()) {
      std::string joined;
      for (const auto& part : c) {
        if (!joined.empty()) joined += "\n\n";
        if (part.is_string()) joined += part.get<std::string>();
        else if (part.is_object() && part.contains("value") && part["value"].is_string()) {
          joined += part["value"].get<std::string>();
        }
      }
      return joined.empty() ? std::string("(no hover information at cursor)") : joined;
    }
    return std::string("(no hover information at cursor)");
  }

  // 解析 Location | Location[] | LocationLink[]
  nlohmann::json list = nlohmann::json::array();
  if (val.is_object()) list.push_back(val);
  else if (val.is_array()) list = val;

  if (list.empty()) {
    return std::string("(no symbol locations found)");
  }

  std::ostringstream out;
  size_t count = 0;
  for (const auto& loc : list) {
    if (!loc.is_object()) continue;
    std::string target_uri;
    int start_line = 0;
    int start_char = 0;
    if (loc.contains("uri") && loc["uri"].is_string()) {
      target_uri = loc["uri"].get<std::string>();
      if (loc.contains("range") && loc["range"].is_object() && loc["range"].contains("start")) {
        start_line = loc["range"]["start"].value("line", 0);
        start_char = loc["range"]["start"].value("character", 0);
      }
    } else if (loc.contains("targetUri") && loc["targetUri"].is_string()) {
      target_uri = loc["targetUri"].get<std::string>();
      const char* rk = loc.contains("targetSelectionRange") ? "targetSelectionRange" : "targetRange";
      if (loc.contains(rk) && loc[rk].is_object() && loc[rk].contains("start")) {
        start_line = loc[rk]["start"].value("line", 0);
        start_char = loc[rk]["start"].value("character", 0);
      }
    }
    if (target_uri.empty()) continue;
    if (count >= 100) {
      out << "... (" << (list.size() - count) << " more locations omitted)\n";
      break;
    }
    out << fileUriToDisplayPath(target_uri, workspace_root)
        << ":" << (start_line + 1) << ":" << (start_char + 1) << "\n";
    ++count;
  }
  return out.str();
}

namespace {

class LspTool final : public agent::ITool {
public:
  explicit LspTool(std::shared_ptr<StdioLspSessionManager> mgr)
      : mgr_(mgr ? std::move(mgr) : std::make_shared<StdioLspSessionManager>()) {}

  llm::ToolSchema schema() const override {
    return {
        "lsp",
        "Precision code navigation via Language Server Protocol (`goToDefinition`, `findReferences`, `goToImplementation`, `hover`). Coordinates are 1-based.",
        {{"type", "object"},
         {"properties", {
             {"operation", {{"type", "string"},
                            {"enum", nlohmann::json::array({"goToDefinition", "findReferences", "goToImplementation", "hover"})}}},
             {"file_path", {{"type", "string"}, {"description", "Workspace file path."}}},
             {"line", {{"type", "integer"}, {"description", "1-based line number."}}},
             {"character", {{"type", "integer"}, {"description", "1-based column/character offset."}}},
         }},
         {"required", nlohmann::json::array({"operation", "file_path", "line", "character"})}},
    };
  }

  int64_t defaultTimeoutMs() const noexcept override { return 60'000; }

  std::string promptGuidance() const override {
    return "Use `grep`/`read` for ordinary search; use `lsp` when textual matches are ambiguous or you need exact symbol definitions, implementations, or references (1-based line and character).";
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    auto p = agent::ITool::presentCall(args, ws);
    p.title = "LSP · " + args.value("operation", std::string{"query"});
    return p;
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string op = args.value("operation", std::string{});
    const std::string raw_path = args.value("file_path", args.value("path", std::string{}));
    const int line = args.value("line", 1);
    const int character = args.value("character", 1);
    if (ctx.workspace_root.empty() || raw_path.empty()) {
      return {"Workspace root and file_path are required for `lsp`", true};
    }

    std::filesystem::path ws_path(utf::utf8ToWide(ctx.workspace_root));
    std::filesystem::path fpath(utf::utf8ToWide(raw_path));
    if (fpath.is_relative()) fpath = ws_path / fpath;
    if (ctx.world) {
      auto checked = ctx.world->resolveWorkspacePath(raw_path, false);
      if (!checked) return {checked.error().message, true};
      fpath = checked.value();
    }

    auto res = mgr_->query(op, ws_path, fpath, line, character, ctx.stop);
    if (!res) return {res.error().message, true};
    return {utf::capUtf8Prefix(res.value(), 16'000), false, nlohmann::json{{"operation", op}}};
  }

private:
  std::shared_ptr<StdioLspSessionManager> mgr_;
};

}  // namespace

void registerLspTool(agent::ToolRegistry& registry,
                     std::shared_ptr<StdioLspSessionManager> manager) {
  registry.registerTool(std::make_shared<LspTool>(std::move(manager)));
}

}  // namespace dsh::proto
