#include "compat/xlsx_reader.h"

#include "compat/paths.h"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <unordered_map>

namespace dsh::compat {

namespace {

constexpr size_t kMaxZipEntries = 10'000;
constexpr size_t kMaxUncompressedTotal = 128u * 1024u * 1024u;
constexpr size_t kMaxSingleEntryBytes = 64u * 1024u * 1024u;

uint16_t readLe16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t readLe32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

struct ZipEntryMeta {
  uint16_t method = 0;
  uint32_t comp_size = 0;
  uint32_t uncomp_size = 0;
  uint32_t local_hdr_offset = 0;
};

Result<std::unordered_map<std::string, ZipEntryMeta>> indexZipCentralDirectory(
    std::span<const uint8_t> buf) {
  if (buf.size() < 22) {
    return Error::make(ErrorDomain::Format, "XLSX_BAD_ZIP", "Archive too small to be a valid .xlsx");
  }
  const size_t min_off = buf.size() > (65535 + 22) ? (buf.size() - 65535 - 22) : 0;
  size_t eocd = SIZE_MAX;
  for (size_t pos = buf.size() - 22;; --pos) {
    if (readLe32(buf.data() + pos) == 0x06054B50u) {
      eocd = pos;
      break;
    }
    if (pos == min_off) break;
  }
  if (eocd == SIZE_MAX) {
    return Error::make(ErrorDomain::Format, "XLSX_NO_EOCD", "ZIP central directory not found");
  }

  const uint16_t total_entries = readLe16(buf.data() + eocd + 10);
  const uint32_t cd_size = readLe32(buf.data() + eocd + 12);
  const uint32_t cd_offset = readLe32(buf.data() + eocd + 16);
  if (total_entries > kMaxZipEntries) {
    return Error::make(ErrorDomain::Format, "XLSX_TOO_MANY_ENTRIES", "Archive exceeds entry limit");
  }
  if (static_cast<uint64_t>(cd_offset) + cd_size > buf.size()) {
    return Error::make(ErrorDomain::Format, "XLSX_CORRUPT_CD", "Central directory out of bounds");
  }

  std::unordered_map<std::string, ZipEntryMeta> out;
  size_t cur = cd_offset;
  const size_t cd_end = cd_offset + cd_size;
  uint64_t total_declared = 0;

  for (uint16_t i = 0; i < total_entries && cur + 46 <= cd_end; ++i) {
    if (readLe32(buf.data() + cur) != 0x02014B50u) {
      return Error::make(ErrorDomain::Format, "XLSX_BAD_CD_ENTRY", "Invalid central directory signature");
    }
    ZipEntryMeta m;
    m.method = readLe16(buf.data() + cur + 10);
    m.comp_size = readLe32(buf.data() + cur + 20);
    m.uncomp_size = readLe32(buf.data() + cur + 24);
    const uint16_t name_len = readLe16(buf.data() + cur + 28);
    const uint16_t extra_len = readLe16(buf.data() + cur + 30);
    const uint16_t comment_len = readLe16(buf.data() + cur + 32);
    m.local_hdr_offset = readLe32(buf.data() + cur + 42);

    if (cur + 46 + name_len + extra_len + comment_len > cd_end) {
      return Error::make(ErrorDomain::Format, "XLSX_TRUNCATED_CD", "Truncated central directory entry");
    }
    total_declared += m.uncomp_size;
    if (total_declared > kMaxUncompressedTotal || m.uncomp_size > kMaxSingleEntryBytes) {
      return Error::make(ErrorDomain::Format, "XLSX_UNCOMPRESSED_QUOTA",
                         "Declared uncompressed size exceeds safety quota");
    }
    std::string name(reinterpret_cast<const char*>(buf.data() + cur + 46), name_len);
    for (char& ch : name) {
      if (ch == '\\') ch = '/';
    }
    if (!name.empty() && name.front() == '/') name.erase(name.begin());
    out.emplace(std::move(name), m);
    cur += 46 + name_len + extra_len + comment_len;
  }
  return out;
}

Result<std::string> extractZipEntry(std::span<const uint8_t> buf, const ZipEntryMeta& m) {
  if (static_cast<uint64_t>(m.local_hdr_offset) + 30 > buf.size()) {
    return Error::make(ErrorDomain::Format, "XLSX_BAD_LOCAL_HDR", "Local header out of bounds");
  }
  const uint8_t* lh = buf.data() + m.local_hdr_offset;
  if (readLe32(lh) != 0x04034B50u) {
    return Error::make(ErrorDomain::Format, "XLSX_BAD_LOCAL_SIG", "Invalid local file signature");
  }
  const uint16_t name_len = readLe16(lh + 26);
  const uint16_t extra_len = readLe16(lh + 28);
  const uint64_t data_off = static_cast<uint64_t>(m.local_hdr_offset) + 30 + name_len + extra_len;
  if (data_off + m.comp_size > buf.size()) {
    return Error::make(ErrorDomain::Format, "XLSX_DATA_OOB", "Compressed entry payload out of bounds");
  }

  if (m.method == 0) {
    if (m.comp_size > kMaxSingleEntryBytes) {
      return Error::make(ErrorDomain::Format, "XLSX_ENTRY_TOO_LARGE", "Stored entry exceeds limit");
    }
    return std::string(reinterpret_cast<const char*>(buf.data() + data_off), m.comp_size);
  }
  if (m.method != 8) {
    return Error::make(ErrorDomain::Format, "XLSX_UNSUPPORTED_METHOD",
                       "Unsupported ZIP compression method: " + std::to_string(m.method));
  }

  std::string out;
  out.resize(m.uncomp_size);
  if (m.uncomp_size == 0) return out;

  z_stream zs{};
  zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(buf.data() + data_off));
  zs.avail_in = m.comp_size;
  zs.next_out = reinterpret_cast<Bytef*>(out.data());
  zs.avail_out = m.uncomp_size;

  if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
    return Error::make(ErrorDomain::Format, "XLSX_ZLIB_INIT", "zlib inflateInit2 failed");
  }
  const int rc = inflate(&zs, Z_FINISH);
  const size_t produced = zs.total_out;
  inflateEnd(&zs);
  if (rc != Z_STREAM_END) {
    return Error::make(ErrorDomain::Format, "XLSX_ZLIB_CORRUPT", "zlib inflate failed on entry");
  }
  out.resize(produced);
  return out;
}

void appendUtf8Codepoint(std::string& dst, uint32_t cp) {
  if (cp <= 0x7Fu) {
    dst.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    dst.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    dst.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    dst.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0x10FFFFu) {
    dst.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    dst.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    dst.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

std::string unescapeXmlEntities(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '&') {
      const size_t semi = raw.find(';', i + 1);
      if (semi != std::string_view::npos && semi - i <= 12) {
        const std::string_view ent = raw.substr(i + 1, semi - i - 1);
        if (ent == "amp") { out.push_back('&'); i = semi; continue; }
        if (ent == "lt") { out.push_back('<'); i = semi; continue; }
        if (ent == "gt") { out.push_back('>'); i = semi; continue; }
        if (ent == "quot") { out.push_back('"'); i = semi; continue; }
        if (ent == "apos") { out.push_back('\''); i = semi; continue; }
        if (ent.size() >= 2 && ent[0] == '#') {
          uint32_t cp = 0;
          if (ent[1] == 'x' || ent[1] == 'X') {
            cp = static_cast<uint32_t>(std::strtoul(std::string(ent.substr(2)).c_str(), nullptr, 16));
          } else {
            cp = static_cast<uint32_t>(std::strtoul(std::string(ent.substr(1)).c_str(), nullptr, 10));
          }
          if (cp > 0) {
            appendUtf8Codepoint(out, cp);
            i = semi;
            continue;
          }
        }
      }
    }
    out.push_back(raw[i]);
  }
  return out;
}

std::string extractXmlAttr(std::string_view tag_body, std::string_view attr_name) {
  size_t pos = 0;
  while (pos < tag_body.size()) {
    const size_t hit = tag_body.find(attr_name, pos);
    if (hit == std::string_view::npos) return {};
    const bool left_ok = (hit == 0) || std::isspace(static_cast<unsigned char>(tag_body[hit - 1])) ||
                         tag_body[hit - 1] == ':';
    size_t eq = hit + attr_name.size();
    while (eq < tag_body.size() && std::isspace(static_cast<unsigned char>(tag_body[eq]))) ++eq;
    if (left_ok && eq < tag_body.size() && tag_body[eq] == '=') {
      size_t q = eq + 1;
      while (q < tag_body.size() && std::isspace(static_cast<unsigned char>(tag_body[q]))) ++q;
      if (q < tag_body.size() && (tag_body[q] == '"' || tag_body[q] == '\'')) {
        const char quote = tag_body[q];
        const size_t close = tag_body.find(quote, q + 1);
        if (close != std::string_view::npos) {
          return unescapeXmlEntities(tag_body.substr(q + 1, close - q - 1));
        }
      }
    }
    pos = hit + attr_name.size();
  }
  return {};
}

std::string_view stripXmlNs(std::string_view name) noexcept {
  const size_t colon = name.find(':');
  return colon == std::string_view::npos ? name : name.substr(colon + 1);
}

bool parseA1Address(std::string_view a1, int& out_row, int& out_col) noexcept {
  size_t i = 0;
  if (i < a1.size() && a1[i] == '$') ++i;
  int64_t col = 0;
  int letters = 0;
  while (i < a1.size() && std::isalpha(static_cast<unsigned char>(a1[i]))) {
    const int d = std::toupper(static_cast<unsigned char>(a1[i])) - 'A' + 1;
    col = col * 26 + d;
    if (col > 16384) return false;
    ++letters;
    ++i;
  }
  if (letters == 0) return false;
  if (i < a1.size() && a1[i] == '$') ++i;
  int64_t row = 0;
  int digits = 0;
  while (i < a1.size() && std::isdigit(static_cast<unsigned char>(a1[i]))) {
    row = row * 10 + (a1[i] - '0');
    if (row > 1048576) return false;
    ++digits;
    ++i;
  }
  if (digits == 0 || row <= 0 || col <= 0) return false;
  out_row = static_cast<int>(row - 1);
  out_col = static_cast<int>(col - 1);
  return true;
}

std::vector<std::string> parseSharedStringsXml(std::string_view xml) {
  std::vector<std::string> out;
  bool in_si = false;
  std::string cur_si;
  size_t pos = 0;
  while (pos < xml.size()) {
    const size_t lt = xml.find('<', pos);
    if (lt == std::string_view::npos) break;
    const size_t gt = xml.find('>', lt + 1);
    if (gt == std::string_view::npos) break;
    std::string_view tag = xml.substr(lt + 1, gt - lt - 1);
    if (tag.empty() || tag[0] == '?' || tag[0] == '!') {
      pos = gt + 1;
      continue;
    }
    const bool closing = tag.front() == '/';
    const bool self_close = tag.back() == '/';
    if (closing) tag.remove_prefix(1);
    if (self_close && !tag.empty()) tag.remove_suffix(1);
    const size_t sp = tag.find_first_of(" \t\r\n");
    const std::string_view name = stripXmlNs(sp == std::string_view::npos ? tag : tag.substr(0, sp));

    if (!closing && !self_close && name == "si") {
      in_si = true;
      cur_si.clear();
    } else if (closing && name == "si") {
      out.push_back(std::move(cur_si));
      cur_si.clear();
      in_si = false;
    } else if (in_si && !closing && !self_close && name == "t") {
      const size_t close_t = xml.find("</", gt + 1);
      if (close_t != std::string_view::npos) {
        cur_si += unescapeXmlEntities(xml.substr(gt + 1, close_t - gt - 1));
        const size_t end_t = xml.find('>', close_t + 2);
        pos = (end_t == std::string_view::npos) ? xml.size() : (end_t + 1);
        continue;
      }
    }
    pos = gt + 1;
  }
  return out;
}

XlsxSheet parseWorksheetXml(std::string_view xml,
                            std::string sheet_name,
                            const std::vector<std::string>& shared_strings) {
  XlsxSheet sheet;
  sheet.name = std::move(sheet_name);

  bool in_cell = false;
  int cur_r = 0;
  int cur_c = 0;
  std::string cur_type;
  std::string cur_val;
  std::string cur_formula;
  std::string cur_inline_t;

  size_t pos = 0;
  while (pos < xml.size()) {
    const size_t lt = xml.find('<', pos);
    if (lt == std::string_view::npos) break;
    const size_t gt = xml.find('>', lt + 1);
    if (gt == std::string_view::npos) break;
    std::string_view raw_tag = xml.substr(lt + 1, gt - lt - 1);
    if (raw_tag.empty() || raw_tag[0] == '?' || raw_tag[0] == '!') {
      pos = gt + 1;
      continue;
    }
    const bool closing = raw_tag.front() == '/';
    const bool self_close = !closing && raw_tag.back() == '/';
    std::string_view tag = raw_tag;
    if (closing) tag.remove_prefix(1);
    if (self_close && !tag.empty()) tag.remove_suffix(1);
    const size_t sp = tag.find_first_of(" \t\r\n");
    const std::string_view name = stripXmlNs(sp == std::string_view::npos ? tag : tag.substr(0, sp));
    const std::string_view attrs = sp == std::string_view::npos ? std::string_view{} : tag.substr(sp + 1);

    if (!closing && name == "c") {
      const std::string ref = extractXmlAttr(attrs, "r");
      if (!self_close && parseA1Address(ref, cur_r, cur_c)) {
        in_cell = true;
        cur_type = extractXmlAttr(attrs, "t");
        cur_val.clear();
        cur_formula.clear();
        cur_inline_t.clear();
      } else {
        in_cell = false;
      }
    } else if (closing && name == "c" && in_cell) {
      XlsxCell cell;
      cell.row = cur_r;
      cell.col = cur_c;
      cell.formula = std::move(cur_formula);
      if (cur_type == "s") {
        const size_t idx = static_cast<size_t>(std::strtoull(cur_val.c_str(), nullptr, 10));
        if (idx < shared_strings.size()) cell.text = shared_strings[idx];
      } else if (cur_type == "inlineStr") {
        cell.text = std::move(cur_inline_t);
      } else if (cur_type == "b") {
        cell.text = (cur_val == "1" || cur_val == "true") ? "TRUE" : "FALSE";
      } else if (cur_type == "str" || cur_type == "e") {
        cell.text = std::move(cur_val);
      } else {
        cell.text = std::move(cur_val);
        cell.numeric = !cell.text.empty();
      }
      if (!cell.text.empty() || !cell.formula.empty()) {
        sheet.max_row = std::max(sheet.max_row, cell.row + 1);
        sheet.max_col = std::max(sheet.max_col, cell.col + 1);
        sheet.cells.push_back(std::move(cell));
      }
      in_cell = false;
    } else if (in_cell && !closing && !self_close && (name == "v" || name == "f" || name == "t")) {
      const size_t close_p = xml.find("</", gt + 1);
      if (close_p != std::string_view::npos) {
        std::string txt = unescapeXmlEntities(xml.substr(gt + 1, close_p - gt - 1));
        if (name == "v") cur_val = std::move(txt);
        else if (name == "f") cur_formula = std::move(txt);
        else cur_inline_t += txt;
        const size_t end_p = xml.find('>', close_p + 2);
        pos = (end_p == std::string_view::npos) ? xml.size() : (end_p + 1);
        continue;
      }
    } else if (!closing && name == "mergeCell") {
      const std::string ref = extractXmlAttr(attrs, "ref");
      const size_t colon = ref.find(':');
      if (colon != std::string::npos) {
        int r0 = 0, c0 = 0, r1 = 0, c1 = 0;
        if (parseA1Address(std::string_view(ref).substr(0, colon), r0, c0) &&
            parseA1Address(std::string_view(ref).substr(colon + 1), r1, c1)) {
          if (r0 > r1) std::swap(r0, r1);
          if (c0 > c1) std::swap(c0, c1);
          sheet.merges.push_back({r0, c0, r1, c1});
          sheet.max_row = std::max(sheet.max_row, r1 + 1);
          sheet.max_col = std::max(sheet.max_col, c1 + 1);
        }
      }
    }
    pos = gt + 1;
  }
  return sheet;
}

}  // namespace

Result<XlsxWorkbook> parseXlsxBytes(std::span<const uint8_t> archive_bytes) {
  auto entries_res = indexZipCentralDirectory(archive_bytes);
  if (!entries_res) return entries_res.error();
  const auto& entries = entries_res.value();

  auto wb_it = entries.find("xl/workbook.xml");
  if (wb_it == entries.end()) {
    return Error::make(ErrorDomain::Format, "XLSX_NO_WORKBOOK", "Missing xl/workbook.xml");
  }
  auto wb_xml = extractZipEntry(archive_bytes, wb_it->second);
  if (!wb_xml) return wb_xml.error();

  std::unordered_map<std::string, std::string> rel_targets;
  if (auto rel_it = entries.find("xl/_rels/workbook.xml.rels"); rel_it != entries.end()) {
    if (auto rel_xml = extractZipEntry(archive_bytes, rel_it->second)) {
      size_t p = 0;
      const std::string_view rv = *rel_xml;
      while ((p = rv.find("<Relationship", p)) != std::string_view::npos) {
        const size_t gt = rv.find('>', p);
        if (gt == std::string_view::npos) break;
        const std::string_view body = rv.substr(p, gt - p);
        const std::string id = extractXmlAttr(body, "Id");
        std::string target = extractXmlAttr(body, "Target");
        if (!id.empty() && !target.empty()) {
          while (!target.empty() && target.front() == '/') target.erase(target.begin());
          if (!target.starts_with("xl/")) target = "xl/" + target;
          rel_targets[id] = std::move(target);
        }
        p = gt + 1;
      }
    }
  }

  std::vector<std::string> shared_strings;
  if (auto ss_it = entries.find("xl/sharedStrings.xml"); ss_it != entries.end()) {
    if (auto ss_xml = extractZipEntry(archive_bytes, ss_it->second)) {
      shared_strings = parseSharedStringsXml(*ss_xml);
    }
  }

  struct SheetDecl {
    std::string name;
    std::string zip_path;
  };
  std::vector<SheetDecl> sheet_decls;
  {
    size_t p = 0;
    const std::string_view wv = *wb_xml;
    int ord = 1;
    while ((p = wv.find("<sheet", p)) != std::string_view::npos) {
      const size_t after = p + 6;
      if (after < wv.size() && !std::isspace(static_cast<unsigned char>(wv[after])) && wv[after] != '/') {
        p = after;
        continue;
      }
      const size_t gt = wv.find('>', after);
      if (gt == std::string_view::npos) break;
      const std::string_view body = wv.substr(after, gt - after);
      std::string sname = extractXmlAttr(body, "name");
      const std::string rid = extractXmlAttr(body, "id");
      if (sname.empty()) sname = "Sheet" + std::to_string(ord);
      std::string zpath;
      if (auto rit = rel_targets.find(rid); rit != rel_targets.end()) {
        zpath = rit->second;
      } else {
        zpath = "xl/worksheets/sheet" + std::to_string(ord) + ".xml";
      }
      sheet_decls.push_back({std::move(sname), std::move(zpath)});
      ++ord;
      p = gt + 1;
    }
  }

  XlsxWorkbook wb;
  for (const auto& sd : sheet_decls) {
    auto sit = entries.find(sd.zip_path);
    if (sit == entries.end()) continue;
    auto sxml = extractZipEntry(archive_bytes, sit->second);
    if (!sxml) continue;
    wb.sheets.push_back(parseWorksheetXml(*sxml, sd.name, shared_strings));
  }
  return wb;
}

Result<XlsxWorkbook> loadXlsxFile(const std::filesystem::path& path) {
  const auto native = toNativeLongPath(path);
  std::error_code ec;
  const auto sz = std::filesystem::file_size(native, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "XLSX_OPEN_FAILED", "Cannot stat .xlsx file");
  }
  if (sz > kMaxSingleEntryBytes) {
    return Error::make(ErrorDomain::Io, "XLSX_TOO_LARGE", ".xlsx archive exceeds 64 MiB limit");
  }
  std::ifstream ifs(native, std::ios::binary);
  if (!ifs) {
    return Error::make(ErrorDomain::Io, "XLSX_OPEN_FAILED", "Cannot open .xlsx file");
  }
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  if (sz > 0 && !ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz))) {
    return Error::make(ErrorDomain::Io, "XLSX_READ_FAILED", "Failed reading .xlsx file bytes");
  }
  return parseXlsxBytes(buf);
}

}  // namespace dsh::compat
