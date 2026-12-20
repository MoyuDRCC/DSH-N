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

namespace dsh::ui {

namespace {

constexpr size_t kMaxRemoteBinaryPreviewBytes = 24u * 1024u * 1024u;
constexpr size_t kMaxTextPreviewBytes = 512u * 1024u;
constexpr uint64_t kMaxPreviewCacheBytes = 256ull * 1024ull * 1024ull;

bool endsWithCi(std::wstring_view s, std::wstring_view suffix) {
  if (s.size() < suffix.size()) return false;
  const size_t off = s.size() - suffix.size();
  for (size_t i = 0; i < suffix.size(); ++i) {
    if (std::towlower(s[off + i]) != std::towlower(suffix[i])) return false;
  }
  return true;
}

bool isSkippedScanDir(std::string_view name) noexcept {
  return name == ".git" || name == "node_modules" || name == "build" || name == "dist" ||
         name == "out" || name == ".venv" || name == "__pycache__" || name == "target" ||
         name == ".next" || name == ".turbo" || name == ".cache" || name == ".vs";
}

Result<std::string> readLocalTextBounded(const std::filesystem::path& native_p, size_t max_bytes) {
  std::error_code ec;
  if (!std::filesystem::exists(native_p, ec) || ec) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "File does not exist");
  }
  if (!std::filesystem::is_regular_file(native_p, ec) || ec) {
    return Error::make(ErrorDomain::Io, "NOT_REGULAR_FILE", "Not a regular file");
  }
  std::ifstream ifs(native_p, std::ios::binary);
  if (!ifs) {
    return Error::make(ErrorDomain::Io, "IO_READ_ERROR", "Cannot open file");
  }
  std::string buf;
  buf.resize(max_bytes);
  ifs.read(buf.data(), static_cast<std::streamsize>(max_bytes));
  buf.resize(static_cast<size_t>(ifs.gcount()));
  return buf;
}

// 采样检测原始字节流是否含 NUL 字节，判定非文本二进制文件（对齐原版 workspace-file/not-text）
bool looksLikeBinaryBytes(std::string_view bytes) noexcept {
  const size_t n = std::min<size_t>(bytes.size(), 8192u);
  return bytes.substr(0, n).find('\0') != std::string_view::npos;
}

// 本地文件读取前置检查：区分不存在与非普通文件
Result<void> checkLocalRegularFile(const std::filesystem::path& abs_path) {
  const auto native_p = compat::toNativeLongPath(abs_path);
  std::error_code ec;
  if (!std::filesystem::exists(native_p, ec) || ec) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "File does not exist");
  }
  if (!std::filesystem::is_regular_file(native_p, ec) || ec) {
    return Error::make(ErrorDomain::Io, "NOT_REGULAR_FILE", "Not a regular file");
  }
  return Result<void>::success();
}

// 按最后修改时间淘汰过期预览缓存（上限 256MB），跳过 keepPath、临时文件及被占用的活跃文件
void prunePreviewCacheDir(const std::filesystem::path& dir,
                          uint64_t maxTotalBytes,
                          const std::filesystem::path& keepPath) {
  std::error_code ec;
  const auto native_dir = compat::toNativeLongPath(dir);
  if (!std::filesystem::exists(native_dir, ec) || ec ||
      !std::filesystem::is_directory(native_dir, ec) || ec) {
    return;
  }
  const auto keep_norm =
      keepPath.empty() ? std::filesystem::path{}
                       : compat::stripNativeLongPathPrefix(keepPath).lexically_normal();
  const auto root_norm = compat::stripNativeLongPathPrefix(dir).lexically_normal();
  struct CacheEntry {
    std::filesystem::path path;
    uint64_t size = 0;
    int64_t mtime = 0;
    bool keep = false;
  };
  std::vector<CacheEntry> entries;
  uint64_t total_bytes = 0;
  for (std::filesystem::recursive_directory_iterator it(
           native_dir, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    std::error_code fe;
    if (!it->is_regular_file(fe) || fe) continue;
    const auto p = it->path();
    if (endsWithCi(p.extension().wstring(), L".tmp")) continue;
    if (p.wstring().find(L"lo-profile") != std::wstring::npos) continue;
    const uint64_t sz = it->file_size(fe);
    if (fe) continue;
    const auto wt = it->last_write_time(fe);
    const int64_t mt = fe ? 0 : wt.time_since_epoch().count();
    const bool is_keep =
        (!keep_norm.empty() && compat::stripNativeLongPathPrefix(p).lexically_normal() == keep_norm);
    total_bytes += sz;
    entries.push_back(CacheEntry{p, sz, mt, is_keep});
  }
  if (total_bytes <= maxTotalBytes) return;

  std::sort(entries.begin(), entries.end(), [](const CacheEntry& a, const CacheEntry& b) {
    return a.mtime < b.mtime;
  });
  for (const auto& entry : entries) {
    if (total_bytes <= maxTotalBytes) break;
    if (entry.keep) continue;
    std::error_code rm_ec;
    // 被正在阅读的窗口或 MediaStore 锁定的活跃文件删除会失败，跳过且不扣减配额
    if (std::filesystem::remove(entry.path, rm_ec) && !rm_ec) {
      total_bytes = (total_bytes > entry.size) ? (total_bytes - entry.size) : 0;
      const auto parent = entry.path.parent_path();
      if (!parent.empty() && compat::stripNativeLongPathPrefix(parent).lexically_normal() != root_norm) {
        std::error_code dir_ec;
        std::filesystem::remove(parent, dir_ec);
      }
    }
  }
}

Result<std::wstring> materializeBinaryPreviewPath(agent::IExecutionWorld& world,
                                                  const std::filesystem::path& cache_root,
                                                  std::string_view raw_req_utf8,
                                                  const std::wstring& resolved_key) {
  if (!world.isRemote()) {
    return resolved_key;
  }
  auto bytes = world.readBinaryFile(raw_req_utf8, kMaxRemoteBinaryPreviewBytes);
  if (!bytes) {
    if (bytes.error().code == "FILE_TOO_LARGE") {
      return Error::make(ErrorDomain::Io, "FILE_TOO_LARGE",
                         "limit:" + std::to_string(kMaxRemoteBinaryPreviewBytes));
    }
    return bytes.error();
  }

  std::filesystem::path ext_src(resolved_key);
  const std::wstring ext = ext_src.extension().wstring();
  // 使用路径+内容双重摘要命名，确保重载更新不覆写旧版 MediaStore 正在懒读取的缓存文件
  const std::string content_hash = crypto::sha256Hex(*bytes);
  const std::string key_hash = crypto::sha256Hex(world.worldId() + ":" + utf::wideToUtf8(resolved_key));
  const std::filesystem::path dir =
      cache_root.empty() ? (std::filesystem::temp_directory_path() / "dsh-remote-preview")
                         : (cache_root / "remote-preview");
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(dir), ec);
  const std::filesystem::path dst =
      dir / (utf::utf8ToWide(key_hash.substr(0, 16) + "_" + content_hash.substr(0, 12)) + ext);
  if (!std::filesystem::exists(compat::toNativeLongPath(dst), ec) || ec) {
    static std::atomic<uint64_t> tmp_seq{0};
#ifdef _WIN32
    const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
#else
    const uint64_t pid = static_cast<uint64_t>(getpid());
#endif
    const std::filesystem::path tmp =
        dst.wstring() + L"." + std::to_wstring(pid) + L"." + std::to_wstring(++tmp_seq) + L".tmp";
    std::ofstream ofs(compat::toNativeLongPath(tmp), std::ios::binary | std::ios::trunc);
    if (!ofs) {
      return Error::make(ErrorDomain::Io, "CACHE_WRITE_FAILED",
                         "Failed writing remote preview cache file");
    }
    if (!bytes->empty()) {
      ofs.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));
    }
    ofs.flush();
    const bool write_ok = ofs.good();
    ofs.close();
    if (!write_ok) {
      std::error_code rm_ec;
      std::filesystem::remove(compat::toNativeLongPath(tmp), rm_ec);
      return Error::make(ErrorDomain::Io, "CACHE_WRITE_FAILED",
                         "Failed flushing remote preview cache file");
    }
    std::error_code ren_ec;
    std::filesystem::rename(compat::toNativeLongPath(tmp), compat::toNativeLongPath(dst), ren_ec);
    if (ren_ec) {
      std::error_code chk_ec;
      const bool already_present = std::filesystem::exists(compat::toNativeLongPath(dst), chk_ec) && !chk_ec;
      std::filesystem::remove(compat::toNativeLongPath(tmp), chk_ec);
      if (!already_present) {
        return Error::make(ErrorDomain::Io, "CACHE_WRITE_FAILED",
                           "Failed finalizing remote preview cache file");
      }
    }
    prunePreviewCacheDir(dir, kMaxPreviewCacheBytes, dst);
  }
  return dst.wstring();
}

std::shared_ptr<el::spreadsheet::Workbook> buildXlsxWorkbook(const std::wstring& local_path) {
  auto wb = std::make_shared<el::spreadsheet::Workbook>();
  el::spreadsheet::XlsxOptions opt;
  opt.maxRows = 200'000;
  opt.maxCols = 1'024;
  const auto native_p = compat::toNativeLongPath(std::filesystem::path(local_path));
  if (!el::spreadsheet::Workbook::loadXlsxFile(native_p.wstring(), wb.get(), opt)) {
    return nullptr;
  }
  return wb;
}

std::shared_ptr<el::spreadsheet::Workbook> buildCsvWorkbook(std::string_view utf8_text,
                                                            std::wstring_view path_hint) {
  auto wb = std::make_shared<el::spreadsheet::Workbook>();
  el::spreadsheet::CsvOptions opt;
  if (endsWithCi(path_hint, L".tsv")) opt.delimiter = '\t';
  std::filesystem::path fp(path_hint);
  const std::wstring sname = fp.filename().wstring().empty() ? L"CSV" : fp.filename().wstring();
  if (!el::spreadsheet::Workbook::parseCsv(utf8_text, wb.get(), opt, sname)) {
    return nullptr;
  }
  return wb;
}

// 抓取本地文件磁盘修改时间与大小，供右侧预览页侦测外部变更
void captureLocalFileDiskMeta(const std::filesystem::path& abs_path, OpenFileTab& tab) {
  std::error_code ec;
  const auto native_p = compat::toNativeLongPath(abs_path);
  const auto wt = std::filesystem::last_write_time(native_p, ec);
  if (!ec) {
    tab.disk_mtime_ns = wt.time_since_epoch().count();
  }
  ec.clear();
  const auto sz = std::filesystem::file_size(native_p, ec);
  if (!ec) {
    tab.disk_size = sz;
  }
  tab.externally_modified = false;
}

// 统一将 Word/PPT/XLS 通过 LibreOffice headless（隔离用户配置目录 + 超时终止）转为缓存 PDF 供原生 PdfViewer 渲染
void convertOfficeToPdfCached(const std::wstring& local_path,
                              const std::filesystem::path& cache_root,
                              std::shared_ptr<el::pdf::PdfDocument>& out_pdf_doc,
                              std::wstring& out_err) {
  out_pdf_doc.reset();
  out_err.clear();

  std::error_code ec;
  const std::filesystem::path src_p(local_path);
  const auto native_src = compat::toNativeLongPath(src_p);
  const auto wt = std::filesystem::last_write_time(native_src, ec);
  const int64_t mt = ec ? 0 : wt.time_since_epoch().count();
  ec.clear();
  const uint64_t sz_raw = std::filesystem::file_size(native_src, ec);
  const uint64_t sz = ec ? 0u : sz_raw;
  ec.clear();

  const std::string cache_key = crypto::sha256Hex(
      utf::wideToUtf8(local_path) + "|" + std::to_string(mt) + "|" + std::to_string(sz));
  const std::filesystem::path base_cache =
      cache_root.empty() ? std::filesystem::temp_directory_path() : cache_root;
  const std::filesystem::path out_dir = base_cache / "office-pdf" / cache_key.substr(0, 24);
  const std::filesystem::path out_pdf = out_dir / (src_p.stem().wstring() + L".pdf");

  if (!std::filesystem::exists(compat::toNativeLongPath(out_pdf), ec) || ec) {
    ec.clear();
    std::filesystem::create_directories(compat::toNativeLongPath(out_dir), ec);
    const std::filesystem::path profile_dir = out_dir / "lo-profile";
    std::filesystem::create_directories(compat::toNativeLongPath(profile_dir), ec);
    const std::wstring profile_url = buildFileUrl(profile_dir.wstring());

#ifdef _WIN32
    // 优先查找默认 LibreOffice 安装路径，否则回退 PATH 中的 soffice.exe
    std::wstring soffice = L"soffice.exe";
    for (const wchar_t* cand : {
             L"C:\\Program Files\\LibreOffice\\program\\soffice.exe",
             L"C:\\Program Files (x86)\\LibreOffice\\program\\soffice.exe"}) {
      ec.clear();
      if (std::filesystem::exists(cand, ec) && !ec) {
        soffice = cand;
        break;
      }
    }
    std::wstring cmd = L"\"" + soffice + L"\" -env:UserInstallation=" + profile_url +
                       L" --headless --nologo --nodefault --norestore --convert-to pdf --outdir \"" +
                       out_dir.wstring() + L"\" \"" + local_path + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    // 统一 ChildEnvironment：LibreOffice 转换子进程不继承宿主敏感变量。
    std::vector<wchar_t> env_block = exec::buildChildEnvironmentBlock({});
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                       env_block.data(), nullptr, &si, &pi)) {
      const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 25000);
      if (wait_rc == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        out_err = L"office:timeout";
      }
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    } else {
      out_err = L"office:no_soffice";
    }
#else
    const std::string profile_arg = "-env:UserInstallation=" + utf::wideToUtf8(profile_url);
    const std::string out_dir_u8 = out_dir.string();
    const std::string src_u8 = utf::wideToUtf8(local_path);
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
      std::vector<char*> argv = {
          const_cast<char*>("soffice"),
          const_cast<char*>(profile_arg.c_str()),
          const_cast<char*>("--headless"),
          const_cast<char*>("--nologo"),
          const_cast<char*>("--nodefault"),
          const_cast<char*>("--norestore"),
          const_cast<char*>("--convert-to"),
          const_cast<char*>("pdf"),
          const_cast<char*>("--outdir"),
          const_cast<char*>(out_dir_u8.c_str()),
          const_cast<char*>(src_u8.c_str()),
          nullptr,
      };
      ::execvp("soffice", argv.data());
      ::_exit(127);
    } else if (pid > 0) {
      int status = 0;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25);
      bool finished = false;
      while (std::chrono::steady_clock::now() < deadline) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
          finished = true;
          break;
        }
        if (r < 0) {
          finished = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      if (!finished) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        out_err = L"office:timeout";
      } else if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        out_err = L"office:no_soffice";
      }
    } else {
      out_err = L"office:spawn_failed";
    }
#endif
    // 清理临时 LibreOffice 隔离配置目录，保留转换后的 PDF 缓存并按 256MB 上限淘汰旧条目
    std::error_code rm_ec;
    std::filesystem::remove_all(compat::toNativeLongPath(profile_dir), rm_ec);
    prunePreviewCacheDir(base_cache / "office-pdf", kMaxPreviewCacheBytes, out_pdf);
  }

  ec.clear();
  if (std::filesystem::exists(compat::toNativeLongPath(out_pdf), ec) && !ec) {
    out_pdf_doc = el::pdf::PdfDocument::openFile(out_pdf.wstring());
  }
  if (!out_pdf_doc && out_err.empty()) {
    out_err = L"office:convert_failed";
  }
}

// 加载本地 .docx 文件为原生 Word 文档模型（适配 Windows 长路径）
std::shared_ptr<el::docx::Document> buildWordDocument(const std::wstring& path, std::wstring& out_err) {
  auto doc = std::make_shared<el::docx::Document>();
  std::string err;
  const auto native_p = compat::toNativeLongPath(std::filesystem::path(path));
  if (!el::docx::Document::loadDocxFile(native_p.wstring(), doc.get(), {}, &err)) {
    out_err = utf::utf8ToWide(err);
    return nullptr;
  }
  out_err.clear();
  return doc;
}

// 加载本地 .pptx 文件为原生 PowerPoint 演示文稿模型（适配 Windows 长路径）
std::shared_ptr<el::pptx::Presentation> buildPresentation(const std::wstring& path, std::wstring& out_err) {
  auto deck = std::make_shared<el::pptx::Presentation>();
  std::string err;
  const auto native_p = compat::toNativeLongPath(std::filesystem::path(path));
  if (!el::pptx::Presentation::loadPptxFile(native_p.wstring(), deck.get(), {}, &err)) {
    out_err = utf::utf8ToWide(err);
    return nullptr;
  }
  out_err.clear();
  return deck;
}

// 统一按预览类型加载本地/落盘后的二进制文档载荷（PDF / OfficePdf / Word / PPT / XLSX）
void loadBinaryPreviewPayload(FilePreviewKind kind,
                              bool is_xlsx,
                              const std::wstring& local_path,
                              const std::filesystem::path& cache_root,
                              OpenFileTab& tab) {
  tab.pdf_doc.reset();
  tab.workbook.reset();
  tab.word_doc.reset();
  tab.ppt_doc.reset();
  tab.office_pdf_error.clear();
  if (kind == FilePreviewKind::Pdf) {
    tab.pdf_doc = el::pdf::PdfDocument::openFile(local_path);
  } else if (kind == FilePreviewKind::OfficePdf) {
    convertOfficeToPdfCached(local_path, cache_root, tab.pdf_doc, tab.office_pdf_error);
  } else if (kind == FilePreviewKind::WordDoc) {
    tab.word_doc = buildWordDocument(local_path, tab.office_pdf_error);
  } else if (kind == FilePreviewKind::Presentation) {
    tab.ppt_doc = buildPresentation(local_path, tab.office_pdf_error);
  } else if (is_xlsx) {
    tab.workbook = buildXlsxWorkbook(local_path);
  }
}

}  // namespace

FilePreviewKind detectFilePreviewKind(std::wstring_view path) {
  if (endsWithCi(path, L".html") || endsWithCi(path, L".htm")) return FilePreviewKind::Html;
  if (endsWithCi(path, L".md") || endsWithCi(path, L".markdown")) return FilePreviewKind::Markdown;
  if (endsWithCi(path, L".pdf")) return FilePreviewKind::Pdf;
  if (endsWithCi(path, L".docx")) return FilePreviewKind::WordDoc;
  if (endsWithCi(path, L".pptx")) return FilePreviewKind::Presentation;
  if (endsWithCi(path, L".doc") || endsWithCi(path, L".ppt") || endsWithCi(path, L".xls")) {
    return FilePreviewKind::OfficePdf;
  }
  if (endsWithCi(path, L".xlsx") || endsWithCi(path, L".csv") || endsWithCi(path, L".tsv")) {
    return FilePreviewKind::Spreadsheet;
  }
  if (endsWithCi(path, L".png") || endsWithCi(path, L".jpg") || endsWithCi(path, L".jpeg") ||
      endsWithCi(path, L".webp") || endsWithCi(path, L".gif") || endsWithCi(path, L".bmp") ||
      endsWithCi(path, L".svg") || endsWithCi(path, L".ico")) {
    return FilePreviewKind::Image;
  }
  // 常见不可预览的二进制扩展名直接归类为 UnsupportedBinary，避免误读入编辑器
  static constexpr std::wstring_view kBinaryExts[] = {
      L".exe", L".dll", L".pdb", L".obj", L".lib", L".so", L".dylib",
      L".zip", L".7z", L".rar", L".tar", L".gz", L".zst",
      L".mp4", L".mov", L".avi", L".mkv", L".mp3", L".wav", L".flac",
      L".ttf", L".otf", L".woff", L".woff2", L".sqlite", L".db",
      L".psd",
  };
  for (std::wstring_view ext : kBinaryExts) {
    if (endsWithCi(path, ext)) return FilePreviewKind::UnsupportedBinary;
  }
  return FilePreviewKind::Code;
}

bool isBinaryPreviewKind(FilePreviewKind kind) noexcept {
  return kind == FilePreviewKind::Image || kind == FilePreviewKind::Pdf ||
         kind == FilePreviewKind::OfficePdf || kind == FilePreviewKind::WordDoc ||
         kind == FilePreviewKind::Presentation;
}

FileLoadFailureKind classifyFileLoadFailure(const Error& err) noexcept {
  if (err.code == "FILE_NOT_FOUND" || err.code == "CONFIG_NOT_FOUND") {
    return FileLoadFailureKind::NotFound;
  }
  if (err.code == "NOT_REGULAR_FILE" || err.code == "IS_DIRECTORY") {
    return FileLoadFailureKind::NotRegularFile;
  }
  if (err.code == "FILE_NOT_TEXT") {
    return FileLoadFailureKind::NotText;
  }
  if (err.code == "FILE_TOO_LARGE") {
    return FileLoadFailureKind::TooLarge;
  }
  return FileLoadFailureKind::Unavailable;
}

uint64_t parseFileTooLargeLimitBytes(const Error& err) noexcept {
  if (err.code != "FILE_TOO_LARGE") return 0;
  const std::string_view msg(err.message);
  if (msg.starts_with("limit:")) {
    uint64_t v = 0;
    for (size_t i = 6; i < msg.size(); ++i) {
      if (msg[i] < '0' || msg[i] > '9') break;
      v = v * 10u + static_cast<uint64_t>(msg[i] - '0');
    }
    if (v > 0) return v;
  }
  return kMaxTextPreviewBytes;
}

OpenFileTab makeFailedFileTab(const std::wstring& path,
                              FileLoadFailureKind failure,
                              std::wstring message,
                              bool read_only,
                              uint64_t limit_bytes) {
  OpenFileTab tab;
  tab.path = path;
  tab.local_preview_path = path;
  tab.file_url = buildFileUrl(path);
  tab.preview_kind = detectFilePreviewKind(path);
  tab.binary_spreadsheet = (tab.preview_kind == FilePreviewKind::Spreadsheet && endsWithCi(path, L".xlsx"));
  tab.preview_mode = (tab.preview_kind != FilePreviewKind::Code);
  tab.read_only = read_only;
  tab.language = guessEditorLanguage(path);
  tab.loading = false;
  tab.has_content = false;
  tab.load_failure = failure;
  tab.load_failure_msg = std::move(message);
  tab.load_failure_limit_bytes = (failure == FileLoadFailureKind::TooLarge)
                                     ? (limit_bytes > 0 ? limit_bytes : kMaxTextPreviewBytes)
                                     : 0;
  return tab;
}

OpenFileTab makeLoadingFileTab(const std::wstring& path, bool read_only, bool is_remote) {
  OpenFileTab tab;
  tab.path = path;
  tab.local_preview_path = path;
  tab.file_url = buildFileUrl(path);
  tab.preview_kind = detectFilePreviewKind(path);
  tab.binary_spreadsheet = (tab.preview_kind == FilePreviewKind::Spreadsheet && endsWithCi(path, L".xlsx"));
  tab.preview_mode = (tab.preview_kind != FilePreviewKind::Code);
  tab.read_only = read_only;
  tab.is_remote = is_remote;
  tab.language = guessEditorLanguage(path);
  tab.loading = true;
  tab.has_content = false;
  tab.loading_started_ms = el::animationNowMs();
  return tab;
}

std::wstring buildFileUrl(std::wstring_view abs_path) {
  std::string utf8 = utf::wideToUtf8(abs_path);
  for (char& ch : utf8) {
    if (ch == '\\') ch = '/';
  }
  std::string out = "file:///";
  if (!utf8.empty() && utf8.front() == '/') utf8.erase(utf8.begin());
  for (unsigned char c : utf8) {
    const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                      c == '/' || c == ':' || c == '-' || c == '_' || c == '.' || c == '~';
    if (safe) {
      out.push_back(static_cast<char>(c));
    } else {
      char buf[4];
      std::snprintf(buf, sizeof(buf), "%%%02X", static_cast<unsigned int>(c));
      out.append(buf);
    }
  }
  return utf::utf8ToWide(out);
}

// 远程 HTML 缓存至本地预览副本，返回落盘后的本地路径（失败返回空串）
std::wstring materializeRemoteHtmlPreview(agent::IExecutionWorld& world,
                                          const std::filesystem::path& cache_root,
                                          const std::wstring& resolved_key,
                                          const std::string& html_bytes) {
  const std::string key_hash = crypto::sha256Hex(world.worldId() + ":" + utf::wideToUtf8(resolved_key));
  const std::filesystem::path dir =
      cache_root.empty() ? (std::filesystem::temp_directory_path() / "dsh-remote-preview")
                         : (cache_root / "remote-preview");
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(dir), ec);
  const std::filesystem::path dst = dir / (utf::utf8ToWide(key_hash.substr(0, 24)) + L".html");
  std::ofstream ofs(compat::toNativeLongPath(dst), std::ios::binary | std::ios::trunc);
  if (!ofs) return {};
  ofs.write(html_bytes.data(), static_cast<std::streamsize>(html_bytes.size()));
  ofs.close();
  prunePreviewCacheDir(dir, kMaxPreviewCacheBytes, dst);
  return dst.wstring();
}

Result<OpenFileTab> loadNewWorkspaceFileTab(agent::IExecutionWorld& world,
                                            const std::filesystem::path& cache_root,
                                            std::wstring_view raw_utf16_req,
                                            const std::wstring& resolved_key) {
  const std::string req_u8 = utf::wideToUtf8(raw_utf16_req);
  const FilePreviewKind kind = detectFilePreviewKind(resolved_key);
  const bool is_xlsx = (kind == FilePreviewKind::Spreadsheet && endsWithCi(resolved_key, L".xlsx"));

  OpenFileTab tab;
  std::wstring local_path = resolved_key;
  bool truncated = false;
  uint64_t total_bytes = 0;

  if (!world.isRemote()) {
    auto chk = checkLocalRegularFile(std::filesystem::path(resolved_key));
    if (!chk) return chk.error();
  }

  if (kind == FilePreviewKind::UnsupportedBinary) {
    // 不可预览的二进制文件跳过正文读取，先确认文件存在后查询大小供 UI 提示
    if (!world.isRemote()) {
      std::error_code ec;
      const auto fsz = std::filesystem::file_size(
          compat::toNativeLongPath(std::filesystem::path(resolved_key)), ec);
      if (!ec) total_bytes = fsz;
    } else {
      auto st = world.statFile(utf::wideToUtf8(resolved_key));
      if (!st) return st.error();
      if (!st->exists) return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Remote file not found");
      if (st->is_dir) return Error::make(ErrorDomain::Io, "NOT_REGULAR_FILE", "Not a regular file");
      total_bytes = st->size_bytes;
    }
  } else if (isBinaryPreviewKind(kind) || is_xlsx) {
    auto mat = materializeBinaryPreviewPath(world, cache_root, req_u8, resolved_key);
    if (!mat) return mat.error();
    local_path = std::move(mat.value());
    loadBinaryPreviewPayload(kind, is_xlsx, local_path, cache_root, tab);
  } else {
    auto rd = world.readFile({req_u8, 1, 0, kMaxTextPreviewBytes});
    if (!rd) return rd.error();
    if (looksLikeBinaryBytes(rd.value().content)) {
      return Error::make(ErrorDomain::Io, "FILE_NOT_TEXT", "Binary file cannot be previewed as text");
    }
    truncated = rd.value().truncated;
    total_bytes = rd.value().content.size();
    if (!world.isRemote()) {
      std::error_code ec;
      const auto fsz = std::filesystem::file_size(
          compat::toNativeLongPath(std::filesystem::path(resolved_key)), ec);
      if (!ec) {
        total_bytes = fsz;
        if (fsz > kMaxTextPreviewBytes) truncated = true;
      }
    }
    tab.content = utf::utf8ToWide(rd.value().content);
    if (kind == FilePreviewKind::Spreadsheet) {
      tab.workbook = buildCsvWorkbook(rd.value().content, resolved_key);
    } else if (world.isRemote() && kind == FilePreviewKind::Html) {
      if (auto cached = materializeRemoteHtmlPreview(world, cache_root, resolved_key, rd.value().content);
          !cached.empty()) {
        local_path = std::move(cached);
      }
    }
  }

  tab.path = resolved_key;
  tab.local_preview_path = local_path;
  tab.file_url = buildFileUrl(local_path);
  tab.preview_kind = kind;
  tab.binary_spreadsheet = is_xlsx;
  tab.is_remote = world.isRemote();
  tab.preview_mode = (kind != FilePreviewKind::Code);
  tab.truncated = truncated;
  tab.total_bytes = total_bytes;
  tab.language = guessEditorLanguage(resolved_key);
  tab.dirty = false;
  tab.loading = false;
  tab.has_content = (kind != FilePreviewKind::UnsupportedBinary);
  tab.load_failure = FileLoadFailureKind::None;
  tab.meta_failure = FileLoadFailureKind::None;
  if (!world.isRemote()) {
    captureLocalFileDiskMeta(std::filesystem::path(resolved_key), tab);
  }
  return tab;
}

Result<OpenFileTab> loadLocalReadOnlyFileTab(const std::filesystem::path& abs_path,
                                             const std::filesystem::path& cache_root) {
  auto chk = checkLocalRegularFile(abs_path);
  if (!chk) return chk.error();
  const auto native_p = compat::toNativeLongPath(abs_path);
  std::error_code ec;
  const std::wstring key = abs_path.wstring();
  const FilePreviewKind kind = detectFilePreviewKind(key);
  const bool is_xlsx = (kind == FilePreviewKind::Spreadsheet && endsWithCi(key, L".xlsx"));

  OpenFileTab tab;
  const uint64_t total_bytes = std::filesystem::file_size(native_p, ec);
  const uint64_t fsz = ec ? 0u : total_bytes;
  bool truncated = false;

  if (kind == FilePreviewKind::UnsupportedBinary) {
    // 不可预览的二进制文件跳过内容读取
  } else if (isBinaryPreviewKind(kind) || is_xlsx) {
    loadBinaryPreviewPayload(kind, is_xlsx, key, cache_root, tab);
  } else {
    auto rd = readLocalTextBounded(native_p, kMaxTextPreviewBytes);
    if (!rd) return rd.error();
    if (looksLikeBinaryBytes(*rd)) {
      return Error::make(ErrorDomain::Io, "FILE_NOT_TEXT", "Binary file cannot be previewed as text");
    }
    truncated = (fsz > kMaxTextPreviewBytes);
    tab.content = utf::utf8ToWide(*rd);
    if (kind == FilePreviewKind::Spreadsheet) {
      tab.workbook = buildCsvWorkbook(*rd, key);
    }
  }

  tab.path = key;
  tab.local_preview_path = key;
  tab.file_url = buildFileUrl(key);
  tab.preview_kind = kind;
  tab.binary_spreadsheet = is_xlsx;
  tab.preview_mode = (kind != FilePreviewKind::Code);
  tab.read_only = true;
  tab.truncated = truncated;
  tab.total_bytes = fsz;
  tab.language = guessEditorLanguage(key);
  tab.dirty = false;
  tab.loading = false;
  tab.has_content = (kind != FilePreviewKind::UnsupportedBinary);
  tab.load_failure = FileLoadFailureKind::None;
  tab.meta_failure = FileLoadFailureKind::None;
  captureLocalFileDiskMeta(abs_path, tab);
  return tab;
}

Result<void> reloadOpenFileTab(agent::IExecutionWorld& world,
                               const std::filesystem::path& cache_root,
                               OpenFileTab& tab) {
  tab.is_remote = world.isRemote();
  auto markReloadFailed = [&](const Error& err) -> Result<void> {
    tab.content.clear();
    tab.pdf_doc.reset();
    tab.workbook.reset();
    tab.word_doc.reset();
    tab.ppt_doc.reset();
    tab.office_pdf_error.clear();
    tab.dirty = false;
    tab.loading = false;
    tab.has_content = false;
    tab.truncated = false;
    tab.externally_modified = false;
    tab.meta_failure = FileLoadFailureKind::None;
    tab.meta_failure_msg.clear();
    tab.load_failure = classifyFileLoadFailure(err);
    tab.load_failure_msg = utf::utf8ToWide(err.message);
    tab.load_failure_limit_bytes = parseFileTooLargeLimitBytes(err);
    ++tab.reload_rev;
    return err;
  };

  if (!world.isRemote()) {
    auto chk = checkLocalRegularFile(std::filesystem::path(tab.path));
    if (!chk) return markReloadFailed(chk.error());
  }

  if (tab.preview_kind == FilePreviewKind::UnsupportedBinary) {
    if (!world.isRemote()) {
      std::error_code ec;
      const auto fsz = std::filesystem::file_size(
          compat::toNativeLongPath(std::filesystem::path(tab.path)), ec);
      if (!ec) tab.total_bytes = fsz;
      captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
    } else {
      auto st = world.statFile(utf::wideToUtf8(tab.path));
      if (!st) return markReloadFailed(st.error());
      if (!st->exists) return markReloadFailed(Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Remote file not found"));
      if (st->is_dir) return markReloadFailed(Error::make(ErrorDomain::Io, "NOT_REGULAR_FILE", "Not a regular file"));
      tab.total_bytes = st->size_bytes;
    }
    tab.dirty = false;
    tab.loading = false;
    tab.has_content = false;
    tab.load_failure = FileLoadFailureKind::None;
    tab.load_failure_msg.clear();
    tab.meta_failure = FileLoadFailureKind::None;
    tab.meta_failure_msg.clear();
    ++tab.reload_rev;
    return Result<void>::success();
  }
  // 工作区外本地只读文件直接按原路径重载，避免经过 LocalWorld 沙箱校验
  if (!world.isRemote() && tab.read_only) {
    const auto native_p = compat::toNativeLongPath(std::filesystem::path(tab.path));
    if (isBinaryPreviewKind(tab.preview_kind) || tab.binary_spreadsheet) {
      loadBinaryPreviewPayload(tab.preview_kind, tab.binary_spreadsheet, tab.path, cache_root, tab);
    } else {
      auto rd = readLocalTextBounded(native_p, kMaxTextPreviewBytes);
      if (!rd) return markReloadFailed(rd.error());
      if (looksLikeBinaryBytes(*rd)) {
        return markReloadFailed(Error::make(ErrorDomain::Io, "FILE_NOT_TEXT", "Binary file cannot be previewed as text"));
      }
      std::error_code ec;
      const auto fsz = std::filesystem::file_size(native_p, ec);
      tab.total_bytes = ec ? rd->size() : fsz;
      tab.truncated = (!ec && fsz > kMaxTextPreviewBytes);
      tab.content = utf::utf8ToWide(*rd);
      if (tab.preview_kind == FilePreviewKind::Spreadsheet) {
        tab.workbook = buildCsvWorkbook(*rd, tab.path);
      }
    }
    tab.dirty = false;
    tab.loading = false;
    tab.has_content = true;
    tab.load_failure = FileLoadFailureKind::None;
    tab.load_failure_msg.clear();
    tab.meta_failure = FileLoadFailureKind::None;
    tab.meta_failure_msg.clear();
    captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
    ++tab.reload_rev;
    return Result<void>::success();
  }
  const std::string path_u8 = utf::wideToUtf8(tab.path);
  if (isBinaryPreviewKind(tab.preview_kind) || tab.binary_spreadsheet) {
    auto mat = materializeBinaryPreviewPath(world, cache_root, path_u8, tab.path);
    if (!mat) return markReloadFailed(mat.error());
    tab.local_preview_path = std::move(mat.value());
    tab.file_url = buildFileUrl(tab.local_preview_path);
    loadBinaryPreviewPayload(tab.preview_kind, tab.binary_spreadsheet, tab.local_preview_path, cache_root, tab);
    tab.dirty = false;
    tab.loading = false;
    tab.has_content = true;
    tab.load_failure = FileLoadFailureKind::None;
    tab.load_failure_msg.clear();
    tab.meta_failure = FileLoadFailureKind::None;
    tab.meta_failure_msg.clear();
    if (!world.isRemote()) {
      captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
    }
    ++tab.reload_rev;
    return Result<void>::success();
  }
  auto rd = world.readFile({path_u8, 1, 0, kMaxTextPreviewBytes});
  if (!rd) return markReloadFailed(rd.error());
  if (looksLikeBinaryBytes(rd.value().content)) {
    return markReloadFailed(Error::make(ErrorDomain::Io, "FILE_NOT_TEXT", "Binary file cannot be previewed as text"));
  }
  tab.truncated = rd.value().truncated;
  tab.total_bytes = rd.value().content.size();
  if (!world.isRemote()) {
    std::error_code ec;
    const auto fsz = std::filesystem::file_size(
        compat::toNativeLongPath(std::filesystem::path(tab.path)), ec);
    if (!ec) {
      tab.total_bytes = fsz;
      tab.truncated = (fsz > kMaxTextPreviewBytes);
    }
  }
  tab.content = utf::utf8ToWide(rd.value().content);
  if (tab.preview_kind == FilePreviewKind::Spreadsheet) {
    tab.workbook = buildCsvWorkbook(rd.value().content, tab.path);
  } else if (world.isRemote() && tab.preview_kind == FilePreviewKind::Html) {
    if (auto cached = materializeRemoteHtmlPreview(world, cache_root, tab.path, rd.value().content);
        !cached.empty()) {
      tab.local_preview_path = std::move(cached);
      tab.file_url = buildFileUrl(tab.local_preview_path);
    }
  } else if (!world.isRemote() && tab.file_url.empty()) {
    tab.file_url = buildFileUrl(tab.local_preview_path.empty() ? tab.path : tab.local_preview_path);
  }
  tab.dirty = false;
  tab.loading = false;
  tab.has_content = true;
  tab.load_failure = FileLoadFailureKind::None;
  tab.load_failure_msg.clear();
  tab.meta_failure = FileLoadFailureKind::None;
  tab.meta_failure_msg.clear();
  if (!world.isRemote()) {
    captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
  }
  ++tab.reload_rev;
  return Result<void>::success();
}

Result<void> loadOrRefreshConfigFileTab(const std::filesystem::path& dsh_home,
                                        compat::ConfigStore& cfg_store,
                                        const compat::NativeUiConfig& current_cfg,
                                        std::unordered_map<std::wstring, OpenFileTab>& open_files,
                                        std::wstring& out_key,
                                        std::wstring& out_title) {
  std::error_code ec;
  std::filesystem::path target = dsh_home / "profiles" / "desktop" / "cordis.patch.yml";
  if (!std::filesystem::exists(compat::toNativeLongPath(target), ec) || ec) {
    target = cfg_store.nativeConfigPath();
  }
  if (!std::filesystem::exists(compat::toNativeLongPath(target), ec) || ec) {
    (void)cfg_store.save(current_cfg);
  }
  out_key = target.wstring();
  out_title = target.filename().wstring();

  auto existing = open_files.find(out_key);
  if (existing == open_files.end() || !existing->second.dirty) {
    std::ifstream ifs(compat::toNativeLongPath(target), std::ios::binary);
    if (!ifs) {
      return Error::make(ErrorDomain::Io, "CONFIG_NOT_FOUND", utf::wideToUtf8(target.wstring()));
    }
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    OpenFileTab& tab = open_files[out_key];
    tab.path = out_key;
    tab.local_preview_path = out_key;
    tab.file_url = buildFileUrl(out_key);
    tab.preview_kind = FilePreviewKind::Code;
    tab.preview_mode = false;
    tab.language = guessEditorLanguage(out_key);
    tab.content = utf::utf8ToWide(content);
    tab.dirty = false;
    tab.loading = false;
    tab.has_content = true;
    tab.load_failure = FileLoadFailureKind::None;
    tab.load_failure_msg.clear();
    tab.meta_failure = FileLoadFailureKind::None;
    tab.meta_failure_msg.clear();
    captureLocalFileDiskMeta(target, tab);
    ++tab.reload_rev;
    if (!tab.controller) tab.controller = el::ui::CodeEditorController::create();
  }
  return Result<void>::success();
}

Result<void> saveOpenFileTab(agent::IExecutionWorld& world, OpenFileTab& tab) {
  if (tab.isReadOnly()) {
    const char* reason = tab.truncated
                             ? "Truncated large file is read-only"
                             : (tab.binary_spreadsheet ? "Binary spreadsheet preview is read-only"
                                                       : "File is read-only");
    return Error::make(ErrorDomain::Sandbox, "READ_ONLY_FILE", reason);
  }
  const std::string content_u8 = utf::wideToUtf8(tab.content);
  auto wr = world.writeFile({utf::wideToUtf8(tab.path), content_u8, false});
  if (!wr) return wr.error();
  if (tab.preview_kind == FilePreviewKind::Spreadsheet && !tab.binary_spreadsheet) {
    tab.workbook = buildCsvWorkbook(content_u8, tab.path);
  } else if (world.isRemote() && tab.preview_kind == FilePreviewKind::Html &&
             !tab.local_preview_path.empty() && tab.local_preview_path != tab.path) {
    std::ofstream ofs(compat::toNativeLongPath(std::filesystem::path(tab.local_preview_path)),
                      std::ios::binary | std::ios::trunc);
    if (ofs) {
      ofs.write(content_u8.data(), static_cast<std::streamsize>(content_u8.size()));
    }
  }
  tab.dirty = false;
  tab.externally_modified = false;
  tab.meta_failure = FileLoadFailureKind::None;
  tab.meta_failure_msg.clear();
  if (!world.isRemote()) {
    captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
  }
  return Result<void>::success();
}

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
