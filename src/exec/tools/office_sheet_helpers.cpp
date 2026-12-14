#include "exec/tools/office_sheet_helpers.h"

#include "base/utf.h"
#include "compat/paths.h"
#include "compat/zip_archive.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace dsh::exec::detail {

namespace {

std::string lowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string trimAscii(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

bool parseColLetters(std::string_view s, int& out_col) {
  if (s.empty() || s.size() > 3) return false;
  int v = 0;
  for (unsigned char ch : s) {
    if (!std::isalpha(ch)) return false;
    v = v * 26 + (std::toupper(ch) - 'A' + 1);
  }
  if (v < 1 || v > 16384) return false;
  out_col = v - 1;
  return true;
}

bool parseRowDigits(std::string_view s, int& out_row) {
  if (s.empty() || s.size() > 7) return false;
  int v = 0;
  for (unsigned char ch : s) {
    if (!std::isdigit(ch)) return false;
    v = v * 10 + (ch - '0');
  }
  if (v < 1 || v > 1048576) return false;
  out_row = v - 1;
  return true;
}

struct A1Token {
  std::optional<int> row;
  std::optional<int> col;
};

Result<A1Token> parseSingleA1Token(std::string_view raw) {
  std::string s = trimAscii(raw);
  if (s.empty()) return Error::make(ErrorDomain::Tool, "OFFICE_INVALID_ARGS", "Empty A1 token");
  std::string cleaned;
  cleaned.reserve(s.size());
  for (char c : s) {
    if (c != '$') cleaned.push_back(c);
  }
  size_t i = 0;
  while (i < cleaned.size() && std::isalpha(static_cast<unsigned char>(cleaned[i]))) ++i;
  const std::string_view col_part(cleaned.data(), i);
  const std::string_view row_part(cleaned.data() + i, cleaned.size() - i);

  A1Token tok;
  if (!col_part.empty()) {
    int c = 0;
    if (!parseColLetters(col_part, c)) {
      return Error::make(ErrorDomain::Tool, "OFFICE_INVALID_ARGS", "Invalid column in A1 range: " + cleaned);
    }
    tok.col = c;
  }
  if (!row_part.empty()) {
    int r = 0;
    if (!parseRowDigits(row_part, r)) {
      return Error::make(ErrorDomain::Tool, "OFFICE_INVALID_ARGS", "Invalid row in A1 range: " + cleaned);
    }
    tok.row = r;
  }
  if (!tok.row && !tok.col) {
    return Error::make(ErrorDomain::Tool, "OFFICE_INVALID_ARGS", "Invalid A1 range token: " + cleaned);
  }
  return tok;
}

std::string columnIndexToA1(int col) {
  std::string out;
  int n = col + 1;
  while (n > 0) {
    --n;
    out.push_back(static_cast<char>('A' + (n % 26)));
    n /= 26;
  }
  std::reverse(out.begin(), out.end());
  return out;
}

std::string escapeCsvField(std::string_view s) {
  bool need_quote = false;
  for (char c : s) {
    if (c == ',' || c == '"' || c == '\n' || c == '\r') {
      need_quote = true;
      break;
    }
  }
  if (!need_quote) return std::string(s);
  std::string out;
  out.reserve(s.size() + 4);
  out.push_back('"');
  for (char c : s) {
    if (c == '"') out.append("\"\"");
    else out.push_back(c);
  }
  out.push_back('"');
  return out;
}

std::string escapeHtml(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': out.append("&amp;"); break;
      case '<': out.append("&lt;"); break;
      case '>': out.append("&gt;"); break;
      case '"': out.append("&quot;"); break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

void resolveSheetBounds(const compat::XlsxSheet& sheet,
                        const std::optional<A1Range>& range,
                        int& r0, int& c0, int& r1, int& c1) {
  const int max_r = std::max(0, sheet.max_row);
  const int max_c = std::max(0, sheet.max_col);
  if (!range.has_value()) {
    r0 = 0;
    c0 = 0;
    r1 = max_r;
    c1 = max_c;
    return;
  }
  r0 = std::max(0, range->r0);
  c0 = std::max(0, range->c0);
  r1 = range->r1 >= 0 ? range->r1 : max_r;
  c1 = range->c1 >= 0 ? range->c1 : max_c;
  if (r1 < r0) std::swap(r0, r1);
  if (c1 < c0) std::swap(c0, c1);
}

void extractXmlAttrValues(std::string_view xml, std::string_view attr_prefix, std::set<std::string>& out) {
  size_t pos = 0;
  while ((pos = xml.find(attr_prefix, pos)) != std::string_view::npos) {
    pos += attr_prefix.size();
    const size_t end = xml.find('"', pos);
    if (end == std::string_view::npos) break;
    std::string val = trimAscii(xml.substr(pos, end - pos));
    pos = end + 1;
    // 跳过主题占位符号（如 +mn-lt / +mj-ea）与空值
    if (val.empty() || val.front() == '+') continue;
    out.insert(std::move(val));
  }
}

#if defined(_WIN32)
int CALLBACK enumFontFamilyProcW(const LOGFONTW* lf, const TEXTMETRICW*, DWORD, LPARAM lparam) {
  if (lf && lf->lfFaceName[0] != L'\0') {
    auto* set = reinterpret_cast<std::unordered_set<std::string>*>(lparam);
    set->insert(lowerAscii(utf::wideToUtf8(lf->lfFaceName)));
  }
  return 1;
}

const std::unordered_set<std::string>& hostInstalledFontFamiliesLower() {
  static const std::unordered_set<std::string> kFonts = []() {
    std::unordered_set<std::string> res;
    HDC hdc = GetDC(nullptr);
    if (hdc) {
      LOGFONTW lf{};
      lf.lfCharSet = DEFAULT_CHARSET;
      EnumFontFamiliesExW(hdc, &lf, &enumFontFamilyProcW, reinterpret_cast<LPARAM>(&res), 0);
      ReleaseDC(nullptr, hdc);
    }
    return res;
  }();
  return kFonts;
}
#endif

}  // namespace

Result<A1Range> parseA1Range(std::string_view expr) {
  std::string s = trimAscii(expr);
  if (s.empty()) {
    return Error::make(ErrorDomain::Tool, "OFFICE_INVALID_ARGS", "A1 range must not be empty");
  }
  // 兼容带 "Sheet1!A1:D10" 前缀的输入
  if (const size_t bang = s.rfind('!'); bang != std::string::npos) {
    s = trimAscii(std::string_view(s).substr(bang + 1));
  }
  const size_t colon = s.find(':');
  if (colon == std::string::npos) {
    auto tok = parseSingleA1Token(s);
    if (!tok) return tok.error();
    A1Range r;
    r.r0 = tok->row.value_or(0);
    r.r1 = tok->row.value_or(-1);
    r.c0 = tok->col.value_or(0);
    r.c1 = tok->col.value_or(-1);
    return r;
  }
  auto t0 = parseSingleA1Token(std::string_view(s).substr(0, colon));
  if (!t0) return t0.error();
  auto t1 = parseSingleA1Token(std::string_view(s).substr(colon + 1));
  if (!t1) return t1.error();

  A1Range r;
  r.r0 = t0->row.value_or(0);
  r.r1 = t1->row.value_or(-1);
  r.c0 = t0->col.value_or(0);
  r.c1 = t1->col.value_or(-1);
  if (r.r1 >= 0 && r.r1 < r.r0) std::swap(r.r0, r.r1);
  if (r.c1 >= 0 && r.c1 < r.c0) std::swap(r.c0, r.c1);
  return r;
}

Result<const compat::XlsxSheet*> findXlsxSheet(const compat::XlsxWorkbook& wb,
                                               std::string_view sheet_name) {
  if (wb.sheets.empty()) {
    return Error::make(ErrorDomain::Tool, "OFFICE_INVALID_FORMAT", "Workbook contains no worksheets");
  }
  if (sheet_name.empty()) {
    return &wb.sheets.front();
  }
  for (const auto& s : wb.sheets) {
    if (s.name == sheet_name) return &s;
  }
  const std::string target_l = lowerAscii(sheet_name);
  for (const auto& s : wb.sheets) {
    if (lowerAscii(s.name) == target_l) return &s;
  }
  std::string avail;
  for (size_t i = 0; i < wb.sheets.size(); ++i) {
    if (i > 0) avail += ", ";
    avail += wb.sheets[i].name;
  }
  return Error::make(ErrorDomain::Tool, "OFFICE_SHEET_NOT_FOUND",
                     "Worksheet '" + std::string(sheet_name) + "' not found (available: " + avail + ")");
}

Result<void> exportXlsxSheetToCsv(const compat::XlsxSheet& sheet,
                                  const std::optional<A1Range>& range,
                                  const std::filesystem::path& out_csv) {
  int r0 = 0, c0 = 0, r1 = 0, c1 = 0;
  resolveSheetBounds(sheet, range, r0, c0, r1, c1);
  constexpr int kMaxCsvCells = 2'000'000;
  const int64_t span_rows = static_cast<int64_t>(r1 - r0 + 1);
  const int64_t span_cols = static_cast<int64_t>(c1 - c0 + 1);
  if (span_rows * span_cols > kMaxCsvCells) {
    return Error::make(ErrorDomain::Tool, "OFFICE_OUTPUT_TOO_LARGE", "Requested worksheet range exceeds CSV cell budget");
  }

  std::map<std::pair<int, int>, const compat::XlsxCell*> grid;
  for (const auto& cell : sheet.cells) {
    if (cell.row >= r0 && cell.row <= r1 && cell.col >= c0 && cell.col <= c1) {
      grid[{cell.row, cell.col}] = &cell;
    }
  }

  std::ofstream ofs(compat::toNativeLongPath(out_csv), std::ios::binary | std::ios::trunc);
  if (!ofs) return Error::make(ErrorDomain::Io, "IO_WRITE_ERROR", "Failed creating CSV output file");

  for (int r = r0; r <= r1; ++r) {
    for (int c = c0; c <= c1; ++c) {
      if (c > c0) ofs.put(',');
      if (auto it = grid.find({r, c}); it != grid.end()) {
        ofs << escapeCsvField(it->second->text);
      }
    }
    ofs << "\r\n";
  }
  return {};
}

Result<void> renderXlsxAreaToHtml(const compat::XlsxSheet& sheet,
                                  const std::optional<A1Range>& range,
                                  const std::filesystem::path& out_html) {
  int r0 = 0, c0 = 0, r1 = 0, c1 = 0;
  resolveSheetBounds(sheet, range, r0, c0, r1, c1);
  // 防止全表无限行列渲染 OOM
  constexpr int kMaxRenderRows = 250;
  constexpr int kMaxRenderCols = 52;
  r1 = std::min(r1, r0 + kMaxRenderRows - 1);
  c1 = std::min(c1, c0 + kMaxRenderCols - 1);

  std::map<std::pair<int, int>, const compat::XlsxCell*> grid;
  for (const auto& cell : sheet.cells) {
    if (cell.row >= r0 && cell.row <= r1 && cell.col >= c0 && cell.col <= c1) {
      grid[{cell.row, cell.col}] = &cell;
    }
  }

  // 计算区域内合并单元格的跨行跨列与被覆盖掩码
  std::map<std::pair<int, int>, std::pair<int, int>> merge_span;
  std::set<std::pair<int, int>> merge_covered;
  for (const auto& m : sheet.merges) {
    const int mr0 = std::max(r0, m.r0);
    const int mc0 = std::max(c0, m.c0);
    const int mr1 = std::min(r1, m.r1);
    const int mc1 = std::min(c1, m.c1);
    if (mr0 > mr1 || mc0 > mc1) continue;
    merge_span[{mr0, mc0}] = {mr1 - mr0 + 1, mc1 - mc0 + 1};
    for (int r = mr0; r <= mr1; ++r) {
      for (int c = mc0; c <= mc1; ++c) {
        if (r != mr0 || c != mc0) merge_covered.insert({r, c});
      }
    }
  }

  std::ofstream ofs(compat::toNativeLongPath(out_html), std::ios::binary | std::ios::trunc);
  if (!ofs) return Error::make(ErrorDomain::Io, "IO_WRITE_ERROR", "Failed creating HTML staging file");

  const std::string title = sheet.name + " (" + columnIndexToA1(c0) + std::to_string(r0 + 1) + ":" +
                            columnIndexToA1(c1) + std::to_string(r1 + 1) + ")";
  ofs << "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>\n"
      << "@page { size: landscape; margin: 10mm; }\n"
      << "body { font-family: 'Segoe UI', 'Microsoft YaHei', Arial, sans-serif; font-size: 10pt; color: #111; margin: 0; }\n"
      << ".hdr { font-weight: 600; font-size: 11pt; margin-bottom: 6px; color: #1f2937; }\n"
      << "table { border-collapse: collapse; width: 100%; table-layout: auto; }\n"
      << "th, td { border: 1px solid #d1d5db; padding: 3px 6px; vertical-align: top; word-break: break-word; }\n"
      << "th { background: #f3f4f6; color: #4b5563; font-weight: 600; text-align: center; font-size: 9pt; }\n"
      << "td.num { text-align: right; font-variant-numeric: tabular-nums; }\n"
      << "</style></head><body><div class=\"hdr\">" << escapeHtml(title) << "</div><table><thead><tr><th></th>";
  for (int c = c0; c <= c1; ++c) {
    ofs << "<th>" << columnIndexToA1(c) << "</th>";
  }
  ofs << "</tr></thead><tbody>\n";

  for (int r = r0; r <= r1; ++r) {
    ofs << "<tr><th>" << (r + 1) << "</th>";
    for (int c = c0; c <= c1; ++c) {
      if (merge_covered.contains({r, c})) continue;
      ofs << "<td";
      if (auto sp = merge_span.find({r, c}); sp != merge_span.end()) {
        if (sp->second.first > 1) ofs << " rowspan=\"" << sp->second.first << "\"";
        if (sp->second.second > 1) ofs << " colspan=\"" << sp->second.second << "\"";
      }
      auto it = grid.find({r, c});
      if (it != grid.end() && it->second->numeric) ofs << " class=\"num\"";
      ofs << ">";
      if (it != grid.end()) ofs << escapeHtml(it->second->text);
      ofs << "</td>";
    }
    ofs << "</tr>\n";
  }
  ofs << "</tbody></table></body></html>\n";
  return {};
}

std::vector<std::string> detectMissingFontsInOoxml(const std::filesystem::path& local_file,
                                                   std::string_view ext) {
  std::vector<std::string> wanted;
  if (ext == "docx") {
    wanted = {"word/fontTable.xml"};
  } else if (ext == "xlsx") {
    wanted = {"xl/styles.xml"};
  } else if (ext == "pptx") {
    wanted = {"ppt/presentation.xml", "ppt/theme/theme1.xml"};
  } else {
    return {};
  }

  auto entries = compat::readZipEntries(local_file, wanted);
  if (!entries) return {};

  std::set<std::string> declared;
  for (const auto& [path, xml] : *entries) {
    if (ext == "docx") {
      extractXmlAttrValues(xml, "w:name=\"", declared);
    } else if (ext == "xlsx") {
      extractXmlAttrValues(xml, "<name val=\"", declared);
    } else if (ext == "pptx") {
      extractXmlAttrValues(xml, "typeface=\"", declared);
    }
  }
  if (declared.empty()) return {};

  std::vector<std::string> missing;
#if defined(_WIN32)
  const auto& installed = hostInstalledFontFamiliesLower();
  if (installed.empty()) return {};
  for (const auto& font : declared) {
    if (!installed.contains(lowerAscii(font))) {
      missing.push_back(font);
    }
  }
#endif
  return missing;
}

}  // namespace dsh::exec::detail
