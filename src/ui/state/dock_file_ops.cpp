#include "ui/state/dock_file_ops.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/xlsx_reader.h"
#include "ui/model/session_projector.h"

#include <algorithm>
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

bool isAsciiAlphaW(wchar_t c) noexcept {
  return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

bool isAsciiDigitW(wchar_t c) noexcept {
  return c >= L'0' && c <= L'9';
}

bool isExplicitFilePathW(std::wstring_view s) noexcept {
  if (s.empty()) return false;
  if (s[0] == L'/' || s[0] == L'\\') return true;
  if (s.size() >= 2 && s[0] == L'.' && (s[1] == L'/' || s[1] == L'\\')) return true;
  if (s.size() >= 3 && s[0] == L'.' && s[1] == L'.' && (s[2] == L'/' || s[2] == L'\\')) return true;
  if (s.size() >= 3 && isAsciiAlphaW(s[0]) && s[1] == L':' && (s[2] == L'/' || s[2] == L'\\')) return true;
  return false;
}

bool startsWithCiW(std::wstring_view s, std::wstring_view prefix) noexcept {
  if (s.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::towlower(s[i]) != std::towlower(prefix[i])) return false;
  }
  return true;
}

int hexDigitVal(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::optional<std::wstring> decodePercentPath(std::wstring_view raw) {
  const std::string u8 = utf::wideToUtf8(raw);
  std::string out;
  out.reserve(u8.size());
  for (size_t i = 0; i < u8.size(); ++i) {
    if (u8[i] == '%') {
      if (i + 2 >= u8.size()) return std::nullopt;
      const int hi = hexDigitVal(u8[i + 1]);
      const int lo = hexDigitVal(u8[i + 2]);
      if (hi < 0 || lo < 0) return std::nullopt;
      out.push_back(static_cast<char>((hi << 4) | lo));
      i += 2;
    } else {
      out.push_back(u8[i]);
    }
  }
  std::wstring decoded = utf::utf8ToWide(out);
  for (wchar_t c : decoded) {
    if (static_cast<uint32_t>(c) < 0x20u || c == 0x7Fu) return std::nullopt;
  }
  return decoded;
}

// 解析 #L24 或 #L24-L30 片段行号
size_t parseHashLineFragment(std::wstring_view frag) noexcept {
  if (frag.size() < 2 || (frag[0] != L'L' && frag[0] != L'l')) return 0;
  size_t i = 1;
  size_t line = 0;
  while (i < frag.size() && isAsciiDigitW(frag[i])) {
    line = line * 10 + static_cast<size_t>(frag[i] - L'0');
    if (line > 10'000'000u) return 0;
    ++i;
  }
  if (line == 0) return 0;
  if (i == frag.size()) return line;
  if (frag[i] != L'-') return 0;
  ++i;
  if (i < frag.size() && (frag[i] == L'L' || frag[i] == L'l')) ++i;
  size_t end_line = 0;
  const size_t digits_start = i;
  while (i < frag.size() && isAsciiDigitW(frag[i])) {
    end_line = end_line * 10 + static_cast<size_t>(frag[i] - L'0');
    if (end_line > 10'000'000u) return 0;
    ++i;
  }
  if (i != frag.size() || i == digits_start || end_line < line) return 0;
  return line;
}

// 解析并剥离路径末尾的 :24 / :24:5 / :24-30 行号后缀（保留 Windows 盘符冒号）；
// matched_suffix 区分“是否识别到行号语法”与“行号数值是否合法”
size_t stripColonLineSuffix(std::wstring& path, bool* matched_suffix = nullptr) {
  if (matched_suffix) *matched_suffix = false;
  if (path.size() < 3) return 0;
  const size_t last_sep = path.find_last_of(L"/\\");
  const size_t min_colon = (last_sep == std::wstring::npos) ? 1u : (last_sep + 1u);

  // 从末尾向前查找最多两段纯数字（:line 或 :line:col 或 :line-end）
  size_t end = path.size();
  size_t pos = end;
  while (pos > min_colon && isAsciiDigitW(path[pos - 1])) --pos;
  if (pos == end || pos <= min_colon) return 0;

  size_t line_colon = std::wstring::npos;
  size_t line_num = 0;
  size_t second_num = 0;
  bool is_range = false;
  bool overflow = false;

  if (path[pos - 1] == L':') {
    const size_t c1 = pos - 1;
    // 检查前一段是否也是 :digits（即 path:line:col）
    size_t p2 = c1;
    while (p2 > min_colon && isAsciiDigitW(path[p2 - 1])) --p2;
    if (p2 < c1 && p2 > min_colon && path[p2 - 1] == L':') {
      line_colon = p2 - 1;
      for (size_t k = p2; k < c1; ++k) {
        line_num = line_num * 10 + static_cast<size_t>(path[k] - L'0');
        if (line_num > 10'000'000u) {
          overflow = true;
          break;
        }
      }
    } else {
      line_colon = c1;
      for (size_t k = pos; k < end; ++k) {
        line_num = line_num * 10 + static_cast<size_t>(path[k] - L'0');
        if (line_num > 10'000'000u) {
          overflow = true;
          break;
        }
      }
    }
  } else if (path[pos - 1] == L'-') {
    is_range = true;
    for (size_t k = pos; k < end; ++k) {
      second_num = second_num * 10 + static_cast<size_t>(path[k] - L'0');
      if (second_num > 10'000'000u) {
        overflow = true;
        break;
      }
    }
    const size_t dash = pos - 1;
    size_t p2 = dash;
    while (p2 > min_colon && isAsciiDigitW(path[p2 - 1])) --p2;
    if (p2 == dash || p2 <= min_colon || path[p2 - 1] != L':') return 0;
    line_colon = p2 - 1;
    for (size_t k = p2; k < dash; ++k) {
      line_num = line_num * 10 + static_cast<size_t>(path[k] - L'0');
      if (line_num > 10'000'000u) {
        overflow = true;
        break;
      }
    }
  } else {
    return 0;
  }

  // 避免把 Windows 盘符 C: 当成行号冒号
  if (line_colon == 1 && isAsciiAlphaW(path[0])) return 0;
  if (line_colon == 0) return 0;
  if (matched_suffix) *matched_suffix = true;
  path.erase(line_colon);
  if (overflow || line_num == 0 || (is_range && second_num < line_num)) return 0;
  return line_num;
}

bool hasNonFileUriScheme(std::wstring_view dest) noexcept {
  if (isExplicitFilePathW(dest)) return false;
  const size_t colon = dest.find(L':');
  if (colon == std::wstring_view::npos || colon == 0) return false;
  if (!isAsciiAlphaW(dest[0])) return false;
  for (size_t i = 1; i < colon; ++i) {
    const wchar_t c = dest[i];
    const bool ok = isAsciiAlphaW(c) || isAsciiDigitW(c) || c == L'+' || c == L'-' || c == L'.';
    if (!ok) return false;
  }
  // 冒号前带扩展名点（如 main.cpp:42 / main.cpp:0）且后接行号语法时视为本地文件，避免把 tel:12345 误判为文件
  if (dest.substr(0, colon).find(L'.') != std::wstring_view::npos) {
    std::wstring probe(dest);
    bool matched_suffix = false;
    (void)stripColonLineSuffix(probe, &matched_suffix);
    if (matched_suffix) return false;
  }
  return true;
}

Result<std::string> readLocalTextBounded(const std::filesystem::path& native_p, size_t max_bytes) {
  std::ifstream ifs(native_p, std::ios::binary);
  if (!ifs) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Cannot open file");
  }
  std::string buf;
  buf.resize(max_bytes);
  ifs.read(buf.data(), static_cast<std::streamsize>(max_bytes));
  buf.resize(static_cast<size_t>(ifs.gcount()));
  return buf;
}

Result<std::wstring> materializeBinaryPreviewPath(agent::IExecutionWorld& world,
                                                  const std::filesystem::path& cache_root,
                                                  std::string_view raw_req_utf8,
                                                  const std::wstring& resolved_key) {
  if (!world.isRemote()) {
    return resolved_key;
  }
  auto bytes = world.readBinaryFile(raw_req_utf8, kMaxRemoteBinaryPreviewBytes);
  if (!bytes) return bytes.error();

  std::filesystem::path ext_src(resolved_key);
  const std::wstring ext = ext_src.extension().wstring();
  const std::string key_hash = crypto::sha256Hex(world.worldId() + ":" + utf::wideToUtf8(resolved_key));
  const std::filesystem::path dir =
      cache_root.empty() ? (std::filesystem::temp_directory_path() / "dsh-remote-preview")
                         : (cache_root / "remote-preview");
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(dir), ec);
  const std::filesystem::path dst = dir / (utf::utf8ToWide(key_hash.substr(0, 24)) + ext);
  std::ofstream ofs(compat::toNativeLongPath(dst), std::ios::binary | std::ios::trunc);
  if (!ofs) {
    return Error::make(ErrorDomain::Io, "CACHE_WRITE_FAILED",
                       "Failed writing remote preview cache file");
  }
  if (!bytes->empty()) {
    ofs.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));
  }
  ofs.close();
  return dst.wstring();
}

std::shared_ptr<el::spreadsheet::Workbook> buildXlsxWorkbook(const std::wstring& local_path) {
  constexpr int kMaxPreviewRows = 200'000;
  constexpr int kMaxPreviewCols = 1'024;
  auto parsed = compat::loadXlsxFile(std::filesystem::path(local_path));
  if (!parsed) return nullptr;
  auto wb = std::make_shared<el::spreadsheet::Workbook>();
  for (const auto& xs : parsed->sheets) {
    el::spreadsheet::Sheet sh;
    sh.name = utf::utf8ToWide(xs.name.empty() ? "Sheet" : xs.name);
    sh.rows = std::clamp(xs.max_row, 1, kMaxPreviewRows);
    sh.cols = std::clamp(xs.max_col, 1, kMaxPreviewCols);
    sh.frozenRows = sh.rows > 1 ? 1 : 0;
    for (const auto& xc : xs.cells) {
      if (xc.row < 0 || xc.row >= kMaxPreviewRows || xc.col < 0 || xc.col >= kMaxPreviewCols) continue;
      el::spreadsheet::Cell c;
      c.text = utf::utf8ToWide(xc.text);
      if (!xc.formula.empty()) {
        c.formula = xc.formula.starts_with('=') ? utf::utf8ToWide(xc.formula)
                                                : (L"=" + utf::utf8ToWide(xc.formula));
      }
      c.numeric = xc.numeric;
      c.bold = (xc.row == 0 && sh.rows > 1);
      sh.setCell(xc.row, xc.col, std::move(c));
    }
    for (const auto& m : xs.merges) {
      if (m.r0 >= 0 && m.r1 < kMaxPreviewRows && m.c0 >= 0 && m.c1 < kMaxPreviewCols) {
        sh.addMerge(m.r0, m.c0, m.r1, m.c1);
      }
    }
    sh.ensureMetrics();
    wb->sheets.push_back(std::move(sh));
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
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &si, &pi)) {
      const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 25000);
      if (wait_rc == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        out_err = L"Office 文档转 PDF 超时，请使用系统应用打开。";
      }
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    } else {
      out_err = L"未检测到 LibreOffice (soffice)，无法转换预览该 Office 文档。";
    }
#else
    const std::string profile_arg = "-env:UserInstallation=" + utf::wideToUtf8(profile_url);
    const std::string out_dir_u8 = out_dir.string();
    const std::string src_u8 = utf::wideToUtf8(local_path);
    const pid_t pid = ::fork();
    if (pid == 0) {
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
        out_err = L"Office 文档转 PDF 超时，请使用系统应用打开。";
      } else if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        out_err = L"未检测到 LibreOffice (soffice)，无法转换预览该 Office 文档。";
      }
    } else {
      out_err = L"启动 Office 转换进程失败。";
    }
#endif
    // 清理临时 LibreOffice 隔离配置目录，保留转换后的 PDF 缓存
    std::error_code rm_ec;
    std::filesystem::remove_all(compat::toNativeLongPath(profile_dir), rm_ec);
  }

  ec.clear();
  if (std::filesystem::exists(compat::toNativeLongPath(out_pdf), ec) && !ec) {
    out_pdf_doc = el::pdf::PdfDocument::openFile(out_pdf.wstring());
  }
  if (!out_pdf_doc && out_err.empty()) {
    out_err = L"Office 文档转 PDF 预览失败，请使用系统应用打开。";
  }
}

}  // namespace

std::optional<ParsedFileLink> parseMarkdownFileLink(std::wstring_view raw_url, bool remote_posix) {
  size_t b = 0;
  size_t e = raw_url.size();
  while (b < e && std::iswspace(raw_url[b])) ++b;
  while (e > b && std::iswspace(raw_url[e - 1])) --e;
  if (b >= e) return std::nullopt;
  std::wstring_view trimmed = raw_url.substr(b, e - b);

  const size_t hash = trimmed.find(L'#');
  std::wstring_view dest = (hash == std::wstring_view::npos) ? trimmed : trimmed.substr(0, hash);
  const std::wstring_view frag = (hash == std::wstring_view::npos) ? std::wstring_view{} : trimmed.substr(hash + 1);
  if (dest.empty() || dest.find(L'?') != std::wstring_view::npos) return std::nullopt;

  // 处理 file:// 协议前缀（兼容 file:///E:/... 与 file://localhost/...）
  bool from_file_uri = false;
  if (startsWithCiW(dest, L"file://")) {
    from_file_uri = true;
    dest.remove_prefix(7);
    if (startsWithCiW(dest, L"localhost/")) {
      dest.remove_prefix(9);
    }
  } else if (hasNonFileUriScheme(dest)) {
    return std::nullopt;
  }

  auto decoded = decodePercentPath(dest);
  if (!decoded || decoded->empty()) return std::nullopt;
  std::wstring path = std::move(*decoded);

  if (from_file_uri && !remote_posix) {
    // file:///C:/foo -> C:/foo
    if (path.size() >= 3 && path[0] == L'/' && isAsciiAlphaW(path[1]) && path[2] == L':') {
      path.erase(0, 1);
    }
  }

  size_t line = 0;
  if (hash != std::wstring_view::npos) {
    line = parseHashLineFragment(frag);
  } else {
    line = stripColonLineSuffix(path);
  }
  if (path.empty()) return std::nullopt;

  return ParsedFileLink{std::move(path), line};
}

std::wstring normalizeFileLookupKey(std::wstring_view raw) {
  std::wstring out;
  out.reserve(raw.size());
  for (wchar_t c : raw) {
    wchar_t nc = (c == L'\\') ? L'/' : c;
#if defined(_WIN32)
    nc = static_cast<wchar_t>(std::towlower(nc));
#endif
    out.push_back(nc);
  }
  while (out.starts_with(L"./")) out.erase(0, 2);
  while (out.size() > 1 && out.back() == L'/') out.pop_back();
  return out;
}

std::wstring extractFileLeafName(std::wstring_view path) {
  const size_t pos = path.find_last_of(L"\\/");
  if (pos != std::wstring_view::npos && pos + 1 < path.size()) {
    return std::wstring(path.substr(pos + 1));
  }
  return std::wstring(path);
}

bool hasFileExtension(std::wstring_view leaf) noexcept {
  const size_t dot = leaf.find_last_of(L'.');
  return dot != std::wstring_view::npos && dot > 0 && dot + 1 < leaf.size();
}

std::wstring encodeFileLinkUrl(std::wstring_view path, size_t line) {
  std::wstring out;
  out.reserve(path.size() + 16);
  for (wchar_t c : path) {
    if (c == L'%') out.append(L"%25");
    else if (c == L'#') out.append(L"%23");
    else if (c == L'?') out.append(L"%3F");
    else out.push_back(c);
  }
  if (line > 0) {
    out.append(L"#L");
    out.append(std::to_wstring(line));
  }
  return out;
}

FilePreviewKind detectFilePreviewKind(std::wstring_view path) {
  if (endsWithCi(path, L".html") || endsWithCi(path, L".htm")) return FilePreviewKind::Html;
  if (endsWithCi(path, L".md") || endsWithCi(path, L".markdown")) return FilePreviewKind::Markdown;
  if (endsWithCi(path, L".pdf")) return FilePreviewKind::Pdf;
  if (endsWithCi(path, L".doc") || endsWithCi(path, L".docx") ||
      endsWithCi(path, L".ppt") || endsWithCi(path, L".pptx") ||
      endsWithCi(path, L".xls")) {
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
         kind == FilePreviewKind::OfficePdf;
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

Result<OpenFileTab> loadNewWorkspaceFileTab(agent::IExecutionWorld& world,
                                            const std::filesystem::path& cache_root,
                                            std::wstring_view raw_utf16_req,
                                            const std::wstring& resolved_key) {
  const std::string req_u8 = utf::wideToUtf8(raw_utf16_req);
  const FilePreviewKind kind = detectFilePreviewKind(resolved_key);
  const bool is_xlsx = (kind == FilePreviewKind::Spreadsheet && endsWithCi(resolved_key, L".xlsx"));

  std::wstring content_w;
  std::wstring local_path = resolved_key;
  std::wstring office_pdf_err;
  std::shared_ptr<el::pdf::PdfDocument> pdf_doc;
  std::shared_ptr<el::spreadsheet::Workbook> workbook;
  bool truncated = false;
  uint64_t total_bytes = 0;

  if (kind == FilePreviewKind::UnsupportedBinary) {
    // 不可预览的二进制文件跳过正文读取，仅查询本地文件大小供 UI 提示
    if (!world.isRemote()) {
      std::error_code ec;
      const auto fsz = std::filesystem::file_size(
          compat::toNativeLongPath(std::filesystem::path(resolved_key)), ec);
      if (!ec) total_bytes = fsz;
    }
  } else if (isBinaryPreviewKind(kind) || is_xlsx) {
    auto mat = materializeBinaryPreviewPath(world, cache_root, req_u8, resolved_key);
    if (!mat) return mat.error();
    local_path = std::move(mat.value());
    if (kind == FilePreviewKind::Pdf) {
      pdf_doc = el::pdf::PdfDocument::openFile(local_path);
    } else if (kind == FilePreviewKind::OfficePdf) {
      convertOfficeToPdfCached(local_path, cache_root, pdf_doc, office_pdf_err);
    } else if (is_xlsx) {
      workbook = buildXlsxWorkbook(local_path);
    }
  } else {
    auto rd = world.readFile({req_u8, 1, 0, kMaxTextPreviewBytes});
    if (!rd) return rd.error();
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
    content_w = utf::utf8ToWide(rd.value().content);
    if (kind == FilePreviewKind::Spreadsheet) {
      workbook = buildCsvWorkbook(rd.value().content, resolved_key);
    } else if (world.isRemote() && kind == FilePreviewKind::Html) {
      // 远程 HTML 缓存至本地预览副本供 WebView 加载
      const std::string key_hash = crypto::sha256Hex(world.worldId() + ":" + utf::wideToUtf8(resolved_key));
      const std::filesystem::path dir =
          cache_root.empty() ? (std::filesystem::temp_directory_path() / "dsh-remote-preview")
                             : (cache_root / "remote-preview");
      std::error_code ec;
      std::filesystem::create_directories(compat::toNativeLongPath(dir), ec);
      const std::filesystem::path dst = dir / (utf::utf8ToWide(key_hash.substr(0, 24)) + L".html");
      std::ofstream ofs(compat::toNativeLongPath(dst), std::ios::binary | std::ios::trunc);
      if (ofs) {
        ofs.write(rd.value().content.data(), static_cast<std::streamsize>(rd.value().content.size()));
        ofs.close();
        local_path = dst.wstring();
      }
    }
  }

  OpenFileTab tab;
  tab.path = resolved_key;
  tab.local_preview_path = local_path;
  tab.file_url = buildFileUrl(local_path);
  tab.preview_kind = kind;
  tab.binary_spreadsheet = is_xlsx;
  tab.preview_mode = (kind != FilePreviewKind::Code);
  tab.truncated = truncated;
  tab.total_bytes = total_bytes;
  tab.language = guessEditorLanguage(resolved_key);
  tab.content = std::move(content_w);
  tab.dirty = false;
  tab.pdf_doc = std::move(pdf_doc);
  tab.workbook = std::move(workbook);
  tab.office_pdf_error = std::move(office_pdf_err);
  if (!world.isRemote()) {
    captureLocalFileDiskMeta(std::filesystem::path(resolved_key), tab);
  }
  return tab;
}

Result<OpenFileTab> loadLocalReadOnlyFileTab(const std::filesystem::path& abs_path,
                                             const std::filesystem::path& cache_root) {
  const auto native_p = compat::toNativeLongPath(abs_path);
  std::error_code ec;
  if (!std::filesystem::exists(native_p, ec) || ec || !std::filesystem::is_regular_file(native_p, ec) || ec) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Cannot open local file");
  }
  const std::wstring key = abs_path.wstring();
  const FilePreviewKind kind = detectFilePreviewKind(key);
  const bool is_xlsx = (kind == FilePreviewKind::Spreadsheet && endsWithCi(key, L".xlsx"));

  std::wstring content_w;
  std::wstring office_pdf_err;
  std::shared_ptr<el::pdf::PdfDocument> pdf_doc;
  std::shared_ptr<el::spreadsheet::Workbook> workbook;
  ec.clear();
  const uint64_t total_bytes = std::filesystem::file_size(native_p, ec);
  const uint64_t fsz = ec ? 0u : total_bytes;
  bool truncated = false;

  if (kind == FilePreviewKind::UnsupportedBinary) {
    // 不可预览的二进制文件跳过内容读取
  } else if (kind == FilePreviewKind::Pdf) {
    pdf_doc = el::pdf::PdfDocument::openFile(key);
  } else if (kind == FilePreviewKind::OfficePdf) {
    convertOfficeToPdfCached(key, cache_root, pdf_doc, office_pdf_err);
  } else if (is_xlsx) {
    workbook = buildXlsxWorkbook(key);
  } else if (!isBinaryPreviewKind(kind)) {
    auto rd = readLocalTextBounded(native_p, kMaxTextPreviewBytes);
    if (!rd) return rd.error();
    truncated = (fsz > kMaxTextPreviewBytes);
    content_w = utf::utf8ToWide(*rd);
    if (kind == FilePreviewKind::Spreadsheet) {
      workbook = buildCsvWorkbook(*rd, key);
    }
  }

  OpenFileTab tab;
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
  tab.content = std::move(content_w);
  tab.dirty = false;
  tab.pdf_doc = std::move(pdf_doc);
  tab.workbook = std::move(workbook);
  tab.office_pdf_error = std::move(office_pdf_err);
  captureLocalFileDiskMeta(abs_path, tab);
  return tab;
}

Result<void> reloadOpenFileTab(agent::IExecutionWorld& world,
                               const std::filesystem::path& cache_root,
                               OpenFileTab& tab) {
  if (tab.preview_kind == FilePreviewKind::UnsupportedBinary) {
    if (!world.isRemote()) {
      std::error_code ec;
      const auto fsz = std::filesystem::file_size(
          compat::toNativeLongPath(std::filesystem::path(tab.path)), ec);
      if (!ec) tab.total_bytes = fsz;
    }
    tab.dirty = false;
    if (!world.isRemote()) {
      captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
    }
    ++tab.reload_rev;
    return Result<void>::success();
  }
  // 工作区外本地只读文件直接按原路径重载，避免经过 LocalWorld 沙箱校验
  if (!world.isRemote() && tab.read_only) {
    const auto native_p = compat::toNativeLongPath(std::filesystem::path(tab.path));
    if (tab.preview_kind == FilePreviewKind::Pdf) {
      tab.pdf_doc = el::pdf::PdfDocument::openFile(tab.path);
    } else if (tab.preview_kind == FilePreviewKind::OfficePdf) {
      convertOfficeToPdfCached(tab.path, cache_root, tab.pdf_doc, tab.office_pdf_error);
    } else if (tab.binary_spreadsheet) {
      tab.workbook = buildXlsxWorkbook(tab.path);
    } else if (!isBinaryPreviewKind(tab.preview_kind)) {
      auto rd = readLocalTextBounded(native_p, kMaxTextPreviewBytes);
      if (!rd) return rd.error();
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
    captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
    ++tab.reload_rev;
    return Result<void>::success();
  }
  const std::string path_u8 = utf::wideToUtf8(tab.path);
  if (isBinaryPreviewKind(tab.preview_kind) || tab.binary_spreadsheet) {
    auto mat = materializeBinaryPreviewPath(world, cache_root, path_u8, tab.path);
    if (!mat) return mat.error();
    tab.local_preview_path = std::move(mat.value());
    tab.file_url = buildFileUrl(tab.local_preview_path);
    if (tab.preview_kind == FilePreviewKind::Pdf) {
      tab.pdf_doc = el::pdf::PdfDocument::openFile(tab.local_preview_path);
    } else if (tab.preview_kind == FilePreviewKind::OfficePdf) {
      convertOfficeToPdfCached(tab.local_preview_path, cache_root, tab.pdf_doc, tab.office_pdf_error);
    } else if (tab.binary_spreadsheet) {
      tab.workbook = buildXlsxWorkbook(tab.local_preview_path);
    }
    if (!world.isRemote()) {
      captureLocalFileDiskMeta(std::filesystem::path(tab.path), tab);
    }
    ++tab.reload_rev;
    return Result<void>::success();
  }
  auto rd = world.readFile({path_u8, 1, 0, kMaxTextPreviewBytes});
  if (!rd) return rd.error();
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
  } else if (world.isRemote() && tab.preview_kind == FilePreviewKind::Html &&
             !tab.local_preview_path.empty()) {
    std::ofstream ofs(compat::toNativeLongPath(std::filesystem::path(tab.local_preview_path)),
                      std::ios::binary | std::ios::trunc);
    if (ofs) {
      ofs.write(rd.value().content.data(), static_cast<std::streamsize>(rd.value().content.size()));
    }
  }
  tab.dirty = false;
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
    captureLocalFileDiskMeta(target, tab);
    ++tab.reload_rev;
    if (!tab.controller) tab.controller = el::ui::CodeEditorController::create();
  }
  return Result<void>::success();
}

Result<void> saveOpenFileTab(agent::IExecutionWorld& world, OpenFileTab& tab) {
  if (tab.isReadOnly()) {
    return Error::make(ErrorDomain::Sandbox, "READ_ONLY_FILE",
                       tab.truncated ? "Truncated large file is read-only" : "External file is read-only");
  }
  const std::string content_u8 = utf::wideToUtf8(tab.content);
  auto wr = world.writeFile({utf::wideToUtf8(tab.path), content_u8, false});
  if (!wr) return wr.error();
  if (tab.preview_kind == FilePreviewKind::Spreadsheet && !tab.binary_spreadsheet) {
    tab.workbook = buildCsvWorkbook(content_u8, tab.path);
  } else if (world.isRemote() && tab.preview_kind == FilePreviewKind::Html &&
             !tab.local_preview_path.empty()) {
    std::ofstream ofs(compat::toNativeLongPath(std::filesystem::path(tab.local_preview_path)),
                      std::ios::binary | std::ios::trunc);
    if (ofs) {
      ofs.write(content_u8.data(), static_cast<std::streamsize>(content_u8.size()));
    }
  }
  tab.dirty = false;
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
