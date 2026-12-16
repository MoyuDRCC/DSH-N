#include "compat/attachments.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace dsh::compat {

namespace {

std::string trim(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

uint16_t readBe16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint16_t readLe16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t readBe32(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

std::optional<std::filesystem::path> readEnvPathUtf8(const char* name) {
#ifdef _WIN32
  const std::wstring wname = utf::utf8ToWide(name);
  wchar_t* val = nullptr;
  size_t len = 0;
  if (_wdupenv_s(&val, &len, wname.c_str()) != 0 || val == nullptr) return std::nullopt;
  std::wstring ws(val);
  std::free(val);
  while (!ws.empty() && (ws.front() == L' ' || ws.front() == L'\t')) ws.erase(ws.begin());
  while (!ws.empty() && (ws.back() == L' ' || ws.back() == L'\t')) ws.pop_back();
  if (ws.empty()) return std::nullopt;
  return std::filesystem::path(ws);
#else
  const char* val = std::getenv(name);
  if (!val || !*val) return std::nullopt;
  const std::string s = trim(val);
  if (s.empty()) return std::nullopt;
  return std::filesystem::path(s);
#endif
}

bool isSkillName(std::string_view name) noexcept {
  // 对齐原版 @deepseek-ai/dsh-skill：/^[a-z0-9]+(?:-[a-z0-9]+)*$/
  if (name.empty() || name.front() == '-' || name.back() == '-') return false;
  bool prev_dash = false;
  for (unsigned char c : name) {
    if (c == '-') {
      if (prev_dash) return false;
      prev_dash = true;
    } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      prev_dash = false;
    } else {
      return false;
    }
  }
  return true;
}

std::optional<SkillDescriptor> parseSkillMarkdownFile(const std::filesystem::path& md) {
  std::ifstream in(toNativeLongPath(md), std::ios::binary);
  if (!in.is_open()) return std::nullopt;

  constexpr size_t kMaxFrontmatterBytes = 65536;
  std::vector<std::string> fm_lines;
  std::string line;
  bool saw_open = false;
  bool saw_close = false;
  size_t total_bytes = 0;
  bool first_line = true;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (first_line) {
      first_line = false;
      // 剥离 Windows 编辑器可能写入的 UTF-8 BOM
      if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
          static_cast<unsigned char>(line[1]) == 0xBB &&
          static_cast<unsigned char>(line[2]) == 0xBF) {
        line.erase(0, 3);
      }
      // 对齐原版 skill-filesystem：首行与闭合分隔符必须精确等于 "---"，禁止吞掉缩进
      if (line != "---") return std::nullopt;
      saw_open = true;
      continue;
    }
    if (line == "---") {
      saw_close = true;
      break;
    }
    total_bytes += line.size() + 1;
    if (total_bytes > kMaxFrontmatterBytes) return std::nullopt;
    fm_lines.push_back(std::move(line));
  }
  if (!saw_open || !saw_close) return std::nullopt;

  auto unquoteScalar = [](std::string v) {
    v = trim(v);
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
      v = v.substr(1, v.size() - 2);
    }
    return v;
  };
  auto parseStrictBool = [](std::string_view v) -> std::optional<bool> {
    std::string low;
    low.reserve(v.size());
    for (unsigned char c : v) low.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    if (low == "true" || low == "yes" || low == "on" || low == "1") return true;
    if (low == "false" || low == "no" || low == "off" || low == "0") return false;
    return std::nullopt;
  };

  SkillDescriptor d;
  d.skill_md_path = md;
  for (size_t i = 0; i < fm_lines.size(); ++i) {
    const std::string& raw = fm_lines[i];
    if (raw.empty() || raw[0] == ' ' || raw[0] == '\t' || raw[0] == '#') continue;
    const size_t colon = raw.find(':');
    if (colon == std::string::npos) continue;
    const std::string key = trim(std::string_view(raw).substr(0, colon));
    std::string val = trim(std::string_view(raw).substr(colon + 1));

    // 支持 YAML 多行块标量（| / > / |- / >-）
    if (val == "|" || val == ">" || val == "|-" || val == ">-" || val == "|+" || val == ">+") {
      const bool folded = (val[0] == '>');
      std::string joined;
      while (i + 1 < fm_lines.size()) {
        const std::string& nxt = fm_lines[i + 1];
        if (!nxt.empty() && nxt[0] != ' ' && nxt[0] != '\t') break;
        ++i;
        const std::string part = trim(nxt);
        if (part.empty()) {
          if (!joined.empty()) joined.push_back('\n');
        } else {
          if (!joined.empty() && joined.back() != '\n') joined.push_back(folded ? ' ' : '\n');
          joined += part;
        }
      }
      val = trim(joined);
    } else {
      val = unquoteScalar(std::move(val));
    }

    // 对齐原版 skill-filesystem：拒绝已废弃的旧调用键名
    if (key == "disableModelInvocation" || key == "modelInvocable" || key == "userInvocable") {
      return std::nullopt;
    }
    if (key == "name") {
      d.name = std::move(val);
    } else if (key == "description") {
      d.description = std::move(val);
    } else if (key == "disable-model-invocation") {
      const auto parsed = parseStrictBool(val);
      if (!parsed.has_value()) return std::nullopt;
      d.disable_model_invocation = *parsed;
    } else if (key == "user-invocable") {
      const auto parsed = parseStrictBool(val);
      if (!parsed.has_value()) return std::nullopt;
      d.user_invocable = *parsed;
    }
  }

  // 对齐原版 skill-filesystem：frontmatter 必须包含合法 kebab-case name 与非空 description
  if (d.name.empty() || !isSkillName(d.name) || d.description.empty()) return std::nullopt;
  return d;
}

void appendInstructionFileIfPresent(const std::filesystem::path& file_path,
                                    std::unordered_set<std::string>& seen_paths,
                                    size_t max_total_bytes,
                                    size_t& total_bytes,
                                    std::vector<InstructionFile>& out) {
  if (total_bytes >= max_total_bytes) return;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(toNativeLongPath(file_path), ec)) return;
  const auto canon = std::filesystem::weakly_canonical(file_path, ec);
  const std::string key = utf::wideToUtf8((ec ? file_path : canon).wstring());
  if (!seen_paths.insert(key).second) return;

  std::ifstream in(toNativeLongPath(file_path), std::ios::binary);
  if (!in.is_open()) return;
  std::ostringstream ss;
  ss << in.rdbuf();
  std::string content = utf::normalizePipeBytesToUtf8(ss.str());
  if (content.empty()) return;

  if (total_bytes + content.size() > max_total_bytes) {
    content = utf::capUtf8Prefix(content, max_total_bytes - total_bytes);
  }
  if (content.empty()) return;
  total_bytes += content.size();
  out.push_back(InstructionFile{stripNativeLongPathPrefix(file_path), std::move(content)});
}

}  // namespace

std::optional<ImageMetadata> inspectImageBytes(std::span<const uint8_t> bytes) noexcept {
  const uint8_t* p = bytes.data();
  const size_t n = bytes.size();
  if (n < 10 || p == nullptr) return std::nullopt;

  // 1) PNG: 89 50 4E 47 0D 0A 1A 0A + IHDR
  if (n >= 24 &&
      p[0] == 0x89 && p[1] == 0x50 && p[2] == 0x4E && p[3] == 0x47 &&
      p[4] == 0x0D && p[5] == 0x0A && p[6] == 0x1A && p[7] == 0x0A &&
      p[12] == 'I' && p[13] == 'H' && p[14] == 'D' && p[15] == 'R') {
    const uint32_t w = readBe32(p + 16);
    const uint32_t h = readBe32(p + 20);
    if (w > 0 && h > 0 && w <= 65535u && h <= 65535u) {
      return ImageMetadata{"image/png", static_cast<int>(w), static_cast<int>(h), static_cast<int64_t>(n)};
    }
    return std::nullopt;
  }

  // 2) GIF87a / GIF89a
  if (n >= 10 &&
      p[0] == 'G' && p[1] == 'I' && p[2] == 'F' && p[3] == '8' &&
      (p[4] == '7' || p[4] == '9') && p[5] == 'a') {
    const uint16_t w = readLe16(p + 6);
    const uint16_t h = readLe16(p + 8);
    if (w > 0 && h > 0) {
      return ImageMetadata{"image/gif", static_cast<int>(w), static_cast<int>(h), static_cast<int64_t>(n)};
    }
    return std::nullopt;
  }

  // 3) JPEG: FF D8 ... SOFn
  if (n >= 4 && p[0] == 0xFF && p[1] == 0xD8) {
    size_t pos = 2;
    while (pos + 4 <= n) {
      while (pos < n && p[pos] != 0xFF) ++pos;
      while (pos < n && p[pos] == 0xFF) ++pos;
      if (pos >= n) break;
      const uint8_t marker = p[pos++];
      if (marker == 0xD9 || marker == 0xDA) break;
      if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;
      if (pos + 2 > n) break;
      const uint16_t seg_len = readBe16(p + pos);
      if (seg_len < 2 || pos + seg_len > n) break;
      const bool is_sof = (marker >= 0xC0 && marker <= 0xCF &&
                           marker != 0xC4 && marker != 0xC8 && marker != 0xCC);
      if (is_sof && seg_len >= 7) {
        const uint16_t h = readBe16(p + pos + 3);
        const uint16_t w = readBe16(p + pos + 5);
        if (w > 0 && h > 0) {
          return ImageMetadata{"image/jpeg", static_cast<int>(w), static_cast<int>(h), static_cast<int64_t>(n)};
        }
        return std::nullopt;
      }
      pos += seg_len;
    }
    return std::nullopt;
  }

  // 4) WebP: RIFF....WEBP (VP8 / VP8L / VP8X)
  if (n >= 30 &&
      p[0] == 'R' && p[1] == 'I' && p[2] == 'F' && p[3] == 'F' &&
      p[8] == 'W' && p[9] == 'E' && p[10] == 'B' && p[11] == 'P') {
    if (p[12] == 'V' && p[13] == 'P' && p[14] == '8' && p[15] == ' ') {
      if (p[23] == 0x9D && p[24] == 0x01 && p[25] == 0x2A) {
        const int w = static_cast<int>(readLe16(p + 26) & 0x3FFFu);
        const int h = static_cast<int>(readLe16(p + 28) & 0x3FFFu);
        if (w > 0 && h > 0) return ImageMetadata{"image/webp", w, h, static_cast<int64_t>(n)};
      }
    } else if (p[12] == 'V' && p[13] == 'P' && p[14] == '8' && p[15] == 'L') {
      if (p[20] == 0x2F) {
        const uint32_t bits = static_cast<uint32_t>(p[21]) |
                              (static_cast<uint32_t>(p[22]) << 8) |
                              (static_cast<uint32_t>(p[23]) << 16) |
                              (static_cast<uint32_t>(p[24]) << 24);
        const int w = static_cast<int>(bits & 0x3FFFu) + 1;
        const int h = static_cast<int>((bits >> 14) & 0x3FFFu) + 1;
        return ImageMetadata{"image/webp", w, h, static_cast<int64_t>(n)};
      }
    } else if (p[12] == 'V' && p[13] == 'P' && p[14] == '8' && p[15] == 'X') {
      const int w = static_cast<int>(p[24] | (static_cast<uint32_t>(p[25]) << 8) | (static_cast<uint32_t>(p[26]) << 16)) + 1;
      const int h = static_cast<int>(p[27] | (static_cast<uint32_t>(p[28]) << 8) | (static_cast<uint32_t>(p[29]) << 16)) + 1;
      if (w > 0 && h > 0) return ImageMetadata{"image/webp", w, h, static_cast<int64_t>(n)};
    }
  }

  return std::nullopt;
}

namespace {

bool isValidSha256Hex(std::string_view s) noexcept {
  if (s.size() != 64) return false;
  for (unsigned char c : s) {
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!hex) return false;
  }
  return true;
}

std::string lowerHex64(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool isWindowsDeviceName(std::string_view name) noexcept {
  const size_t dot = name.find('.');
  std::string_view stem = (dot == std::string_view::npos) ? name : name.substr(0, dot);
  while (!stem.empty() && (stem.back() == '.' || stem.back() == ' ')) stem.remove_suffix(1);
  if (stem.size() < 3 || stem.size() > 4) return false;
  std::string low;
  low.reserve(stem.size());
  for (unsigned char c : stem) low.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
  if (low == "con" || low == "prn" || low == "aux" || low == "nul") return true;
  if (low.size() == 4 && (low.starts_with("com") || low.starts_with("lpt")) && low[3] >= '1' && low[3] <= '9') {
    return true;
  }
  return false;
}

std::filesystem::path pathFromUtf8(std::string_view s) {
#ifdef _WIN32
  return std::filesystem::path(utf::utf8ToWide(s));
#else
  return std::filesystem::path(s);
#endif
}

// 标记不可变内容寻址文件为只读（POSIX 0400，Windows 移除写属性）
void setReadOnlyPermission(const std::filesystem::path& native_path) noexcept {
  std::error_code ec;
#ifdef _WIN32
  std::filesystem::permissions(
      native_path,
      std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
          std::filesystem::perms::others_write,
      std::filesystem::perm_options::remove, ec);
#else
  std::filesystem::permissions(
      native_path, std::filesystem::perms::owner_read,
      std::filesystem::perm_options::replace, ec);
#endif
}

void removeTempFileBestEffort(const std::filesystem::path& native_path) noexcept {
  std::error_code ec;
#ifdef _WIN32
  std::filesystem::permissions(native_path, std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add, ec);
#endif
  std::filesystem::remove(native_path, ec);
}

// 在 files/<sha2>/<sha>/<leaf> 建立指向 file-objects 的硬链接；跨卷或失败时回退为原子拷贝并设只读
Result<void> ensureFileAlias(const std::filesystem::path& obj_path,
                             const std::filesystem::path& host_path) {
  const auto long_obj = toNativeLongPath(obj_path);
  const auto long_host = toNativeLongPath(host_path);
  std::error_code ec;
  std::filesystem::create_directories(toNativeLongPath(host_path.parent_path()), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "ATTACHMENT_MKDIR_FAILED", ec.message());
  }
  if (!std::filesystem::exists(long_host, ec)) {
    std::filesystem::create_hard_link(long_obj, long_host, ec);
    if (ec) {
      std::error_code check_ec;
      if (!std::filesystem::exists(long_host, check_ec)) {
        const auto alias_tmp = host_path.parent_path() / (".tmp-" + crypto::randomUuidV4());
        const auto long_alias_tmp = toNativeLongPath(alias_tmp);
        ec.clear();
        std::filesystem::copy_file(long_obj, long_alias_tmp,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
          removeTempFileBestEffort(long_alias_tmp);
          return Error::make(ErrorDomain::Io, "ATTACHMENT_COPY_FAILED", ec.message());
        }
        std::filesystem::rename(long_alias_tmp, long_host, ec);
        if (ec) {
          if (!std::filesystem::exists(long_host, check_ec)) {
            removeTempFileBestEffort(long_alias_tmp);
            return Error::make(ErrorDomain::Io, "ATTACHMENT_COPY_FAILED", ec.message());
          }
          removeTempFileBestEffort(long_alias_tmp);
        }
      }
    }
  }
  setReadOnlyPermission(long_host);
  return Result<void>::success();
}

}  // namespace

std::string bareAttachmentHex(std::string_view id_or_hex) {
  if (id_or_hex.starts_with("sha256:")) id_or_hex.remove_prefix(7);
  if (!isValidSha256Hex(id_or_hex)) return {};
  return lowerHex64(id_or_hex);
}

std::string canonicalAttachmentId(std::string_view id_or_hex) {
  const std::string hex = bareAttachmentHex(id_or_hex);
  if (hex.empty()) return std::string(id_or_hex);
  return "sha256:" + hex;
}

std::string sanitizeFileLeafName(std::string_view raw_name) {
  if (raw_name.empty()) return "file";
  const size_t sep = raw_name.find_last_of("/\\");
  const std::string_view leaf = (sep == std::string_view::npos) ? raw_name : raw_name.substr(sep + 1);
  std::string clean;
  clean.reserve(leaf.size());
  for (unsigned char c : leaf) {
    if (c <= 0x1F || c == 0x7F) continue;
    if (c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*') {
      clean.push_back('_');
    } else {
      clean.push_back(static_cast<char>(c));
    }
  }
  size_t b = 0;
  while (b < clean.size() && (clean[b] == ' ' || clean[b] == '\t' || clean[b] == '\r' || clean[b] == '\n')) ++b;
  clean.erase(0, b);
  while (!clean.empty() && (clean.back() == ' ' || clean.back() == '\t' || clean.back() == '\r' ||
                            clean.back() == '\n' || clean.back() == '.')) {
    clean.pop_back();
  }
  if (isWindowsDeviceName(clean)) clean.insert(clean.begin(), '_');
  if (clean.size() > 255) clean = utf::capUtf8Prefix(clean, 255);
  while (!clean.empty() && (clean.back() == ' ' || clean.back() == '.')) clean.pop_back();
  if (clean.empty() || clean == "." || clean == "..") return "file";
  return clean;
}

AttachmentStore::AttachmentStore(std::filesystem::path dsh_home)
    : v1_root_(dsh_home / "attachments" / "v1"),
      objects_root_(v1_root_ / "objects"),
      file_objects_root_(v1_root_ / "file-objects"),
      files_root_(v1_root_ / "files"),
      spill_root_(dsh_home / "spill") {}

std::filesystem::path AttachmentStore::objectPath(std::string_view sha256_or_id) const {
  const std::string hex = bareAttachmentHex(sha256_or_id);
  if (hex.empty()) {
    return objects_root_ / "__invalid_attachment_hash__";
  }
  return objects_root_ / hex.substr(0, 2) / hex;
}

std::filesystem::path AttachmentStore::fileObjectPath(std::string_view sha256_or_id) const {
  const std::string hex = bareAttachmentHex(sha256_or_id);
  if (hex.empty()) {
    return file_objects_root_ / "__invalid_attachment_hash__";
  }
  return file_objects_root_ / hex.substr(0, 2) / hex;
}

std::filesystem::path AttachmentStore::fileHostPath(std::string_view sha256_or_id,
                                                    std::string_view raw_name) const {
  const std::string hex = bareAttachmentHex(sha256_or_id);
  if (hex.empty()) {
    return files_root_ / "__invalid_attachment_hash__";
  }
  return files_root_ / hex.substr(0, 2) / hex / pathFromUtf8(sanitizeFileLeafName(raw_name));
}

std::filesystem::path AttachmentStore::filesRoot() const {
  return files_root_;
}

Result<StoredFileAttachment> AttachmentStore::putFile(const std::filesystem::path& src_path,
                                                      std::string_view raw_name) const {
  std::ifstream in(toNativeLongPath(src_path), std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "ATTACHMENT_OPEN_FAILED",
                       "Cannot open source file: " + utf::wideToUtf8(src_path.wstring()));
  }

  const std::string effective_name =
      raw_name.empty() ? utf::wideToUtf8(stripNativeLongPathPrefix(src_path).filename().wstring())
                       : std::string(raw_name);
  const std::string leaf = sanitizeFileLeafName(effective_name);

  // 64 KiB 分块流式计算 SHA-256 并写入暂存文件，避免大文件整读爆内存
  std::error_code ec;
  const auto tmp_dir = v1_root_ / "tmp";
  std::filesystem::create_directories(toNativeLongPath(tmp_dir), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "ATTACHMENT_MKDIR_FAILED", ec.message());
  }
  const auto tmp_path = tmp_dir / ("file-" + crypto::randomUuidV4());
  const auto long_tmp = toNativeLongPath(tmp_path);
  std::ofstream out(long_tmp, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return Error::make(ErrorDomain::Io, "ATTACHMENT_WRITE_FAILED", "Cannot create staged file attachment");
  }

  constexpr size_t kChunkBytes = 64u * 1024u;
  std::array<uint8_t, kChunkBytes> buf{};
  crypto::Sha256 hasher;
  uint64_t total_bytes = 0;
  while (true) {
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    const std::streamsize n = in.gcount();
    if (n > 0) {
      hasher.update(buf.data(), static_cast<size_t>(n));
      out.write(reinterpret_cast<const char*>(buf.data()), n);
      if (!out) {
        out.close();
        removeTempFileBestEffort(long_tmp);
        return Error::make(ErrorDomain::Io, "ATTACHMENT_WRITE_FAILED", "Failed writing staged file attachment");
      }
      total_bytes += static_cast<uint64_t>(n);
    }
    if (in.eof()) break;
    if (in.fail()) {
      out.close();
      removeTempFileBestEffort(long_tmp);
      return Error::make(ErrorDomain::Io, "ATTACHMENT_READ_FAILED", "Failed reading source file attachment");
    }
  }
  out.close();
  if (!out) {
    removeTempFileBestEffort(long_tmp);
    return Error::make(ErrorDomain::Io, "ATTACHMENT_WRITE_FAILED", "Failed closing staged file attachment");
  }

  const std::string hex = crypto::toHexLower(hasher.finalize());
  const auto obj_path = fileObjectPath(hex);
  const auto long_obj = toNativeLongPath(obj_path);
  std::filesystem::create_directories(toNativeLongPath(obj_path.parent_path()), ec);
  if (ec) {
    removeTempFileBestEffort(long_tmp);
    return Error::make(ErrorDomain::Io, "ATTACHMENT_MKDIR_FAILED", ec.message());
  }
  // 原子落盘至 file-objects/<sha2>/<sha>；已存在则直接去重跳过并清理暂存文件
  if (std::filesystem::exists(long_obj, ec)) {
    removeTempFileBestEffort(long_tmp);
  } else {
    std::filesystem::rename(long_tmp, long_obj, ec);
    if (ec) {
      std::error_code check_ec;
      if (!std::filesystem::exists(long_obj, check_ec)) {
        removeTempFileBestEffort(long_tmp);
        return Error::make(ErrorDomain::Io, "ATTACHMENT_PUBLISH_FAILED", ec.message());
      }
      removeTempFileBestEffort(long_tmp);
    }
  }

  const auto host_path = fileHostPath(hex, leaf);
  if (auto alias = ensureFileAlias(obj_path, host_path); !alias) {
    return alias.error();
  }
  setReadOnlyPermission(long_obj);
  return StoredFileAttachment{"sha256:" + hex, leaf, total_bytes, host_path};
}

Result<StoredFileAttachment> AttachmentStore::putFileBytes(std::span<const uint8_t> bytes,
                                                           std::string_view raw_name) const {
  const std::string hex = crypto::toHexLower(crypto::sha256(bytes));
  const std::string leaf = sanitizeFileLeafName(raw_name);
  const auto obj_path = fileObjectPath(hex);
  const auto long_obj = toNativeLongPath(obj_path);
  std::error_code ec;
  if (!std::filesystem::exists(long_obj, ec)) {
    const std::string_view view =
        bytes.empty() ? std::string_view{}
                      : std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (auto wr = writeFileAtomic(obj_path, view, false); !wr) {
      std::error_code check_ec;
      if (!std::filesystem::exists(long_obj, check_ec)) {
        return wr.error();
      }
    }
  }

  const auto host_path = fileHostPath(hex, leaf);
  if (auto alias = ensureFileAlias(obj_path, host_path); !alias) {
    return alias.error();
  }
  setReadOnlyPermission(long_obj);
  return StoredFileAttachment{"sha256:" + hex, leaf, static_cast<uint64_t>(bytes.size()), host_path};
}

Result<std::string> AttachmentStore::putBytes(std::span<const uint8_t> bytes) const {
  const auto digest = crypto::sha256(bytes);
  const std::string hex = crypto::toHexLower(digest);
  const auto dst = objectPath(hex);
  std::error_code ec;
  if (!std::filesystem::exists(toNativeLongPath(dst), ec)) {
    const std::string_view view =
        bytes.empty() ? std::string_view{}
                      : std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    auto wr = writeFileAtomic(dst, view, false);
    if (!wr) return wr.error();
  }
  return hex;
}

Result<std::vector<uint8_t>> AttachmentStore::getBytes(std::string_view sha256_or_id) const {
  const std::string hex = bareAttachmentHex(sha256_or_id);
  if (hex.empty()) {
    return Error::make(ErrorDomain::Format, "INVALID_ATTACHMENT_HASH", "Attachment hash must be 64 hex chars");
  }
  const auto path = toNativeLongPath(objectPath(hex));
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "ATTACHMENT_NOT_FOUND", "Attachment object not found");
  }
  const std::streamoff sz = in.tellg();
  std::vector<uint8_t> out(sz > 0 ? static_cast<size_t>(sz) : size_t{0});
  in.seekg(0, std::ios::beg);
  if (!out.empty()) {
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
  }
  return out;
}

Result<std::filesystem::path> AttachmentStore::writeSpill(std::string_view content) const {
  const std::string id = crypto::randomUuidV4();
  const auto path = spill_root_ / ("spill-" + id + ".txt");
  auto wr = writeFileAtomic(path, content, false);
  if (!wr) return wr.error();
  return path;
}

size_t AttachmentStore::sweepStaleSpills(int max_age_days, uint64_t max_total_bytes) const {
  std::error_code ec;
  if (spill_root_.empty() || !std::filesystem::exists(spill_root_, ec) || ec) return 0;

  struct SpillItem {
    std::filesystem::path path;
    std::filesystem::file_time_type mtime;
    uint64_t size = 0;
  };
  const auto now_ft = std::filesystem::file_time_type::clock::now();
  const auto cutoff = now_ft - std::chrono::hours(24LL * std::max(1, max_age_days));

  std::vector<SpillItem> kept;
  size_t removed = 0;
  uint64_t total_bytes = 0;

  for (const auto& entry : std::filesystem::directory_iterator(spill_root_, ec)) {
    if (ec) break;
    std::error_code iec;
    if (!entry.is_regular_file(iec) || iec) continue;
    const std::string fname = entry.path().filename().string();
    if (!fname.starts_with("spill-") || !fname.ends_with(".txt")) continue;
    const auto mt = entry.last_write_time(iec);
    if (iec) continue;
    const uint64_t fsz = entry.file_size(iec);
    if (iec) continue;
    if (mt < cutoff) {
      if (std::filesystem::remove(entry.path(), iec) && !iec) ++removed;
    } else {
      kept.push_back({entry.path(), mt, fsz});
      total_bytes += fsz;
    }
  }

  // 若剩余总大小超出上限，优先清理最老的 spill 文件直至回落至阈值内
  if (total_bytes > max_total_bytes && !kept.empty()) {
    std::sort(kept.begin(), kept.end(), [](const SpillItem& a, const SpillItem& b) {
      return a.mtime < b.mtime;
    });
    for (const auto& it : kept) {
      if (total_bytes <= max_total_bytes) break;
      std::error_code rec;
      if (std::filesystem::remove(it.path, rec) && !rec) {
        total_bytes = (total_bytes > it.size) ? (total_bytes - it.size) : 0;
        ++removed;
      }
    }
  }
  return removed;
}

void scanSkillDirectory(const std::filesystem::path& skills_dir,
                        bool skip_system_dir,
                        std::unordered_set<std::string>& seen_names,
                        std::vector<SkillDescriptor>& out) {
  std::error_code ec;
  const auto native_root = toNativeLongPath(skills_dir);
  if (!std::filesystem::is_directory(native_root, ec)) return;

  std::vector<std::filesystem::path> dirs;
  std::vector<std::filesystem::path> flat_files;
  for (const auto& entry : std::filesystem::directory_iterator(native_root, ec)) {
    const auto clean = stripNativeLongPathPrefix(entry.path());
    if (entry.is_directory(ec)) {
      if (skip_system_dir && clean.filename() == ".system") continue;
      dirs.push_back(clean);
    } else if (entry.is_regular_file(ec)) {
      std::string ext = utf::wideToUtf8(clean.extension().wstring());
      for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (ext == ".md") flat_files.push_back(clean);
    }
  }
  std::sort(dirs.begin(), dirs.end());
  std::sort(flat_files.begin(), flat_files.end());

  // 子目录 SKILL.md 优先于同级平铺 *.md，保证同名技能覆盖顺序确定
  for (const auto& dir : dirs) {
    const auto md = dir / "SKILL.md";
    if (!std::filesystem::is_regular_file(toNativeLongPath(md), ec)) continue;
    auto parsed = parseSkillMarkdownFile(md);
    if (!parsed || !seen_names.insert(parsed->name).second) continue;
    out.push_back(std::move(*parsed));
  }
  for (const auto& md : flat_files) {
    auto parsed = parseSkillMarkdownFile(md);
    if (!parsed || !seen_names.insert(parsed->name).second) continue;
    out.push_back(std::move(*parsed));
  }
}

std::vector<SkillDescriptor> discoverSkills(const std::filesystem::path& dsh_home,
                                            const std::optional<std::filesystem::path>& workspace_root) {
  // 按原版优先级去重扫描：<ws>/.dsh/skills > <ws>/.agents/skills > ~/.dsh/skills(跳过.system) > $DSH_AGENTS_HOME/skills > $DSH_BUNDLED_SKILL_DIR
  std::vector<SkillDescriptor> out;
  std::unordered_set<std::string> seen_names;
  if (workspace_root.has_value() && !workspace_root->empty()) {
    scanSkillDirectory(*workspace_root / ".dsh" / "skills", false, seen_names, out);
    scanSkillDirectory(*workspace_root / ".agents" / "skills", false, seen_names, out);
  }
  if (!dsh_home.empty()) {
    scanSkillDirectory(dsh_home / "skills", true, seen_names, out);
  }
  if (auto agents_home = readEnvPathUtf8("DSH_AGENTS_HOME")) {
    scanSkillDirectory(*agents_home / "skills", false, seen_names, out);
  } else if (!dsh_home.empty()) {
    const auto parent = dsh_home.parent_path();
    if (!parent.empty() && parent != dsh_home) {
      scanSkillDirectory(parent / ".agents" / "skills", false, seen_names, out);
    }
  }
  if (auto bundled_dir = readEnvPathUtf8("DSH_BUNDLED_SKILL_DIR")) {
    scanSkillDirectory(*bundled_dir, false, seen_names, out);
  }
  std::sort(out.begin(), out.end(), [](const SkillDescriptor& a, const SkillDescriptor& b) {
    return a.name < b.name;
  });
  return out;
}

std::vector<InstructionFile> discoverAgentsInstructions(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& current_dir,
    size_t max_total_bytes,
    const std::optional<std::filesystem::path>& dsh_home) {
  std::vector<InstructionFile> files;
  std::unordered_set<std::string> seen_paths;
  size_t total_bytes = 0;

  // 1) 全局指令链（对齐原版 agents-md：用户级根 ~/.dsh 与 $DSH_AGENTS_HOME 仅加载 AGENTS.md，不加载 CLAUDE.md）
  if (dsh_home.has_value() && !dsh_home->empty()) {
    appendInstructionFileIfPresent(*dsh_home / "AGENTS.md", seen_paths, max_total_bytes, total_bytes, files);
  }
  if (auto agents_home = readEnvPathUtf8("DSH_AGENTS_HOME")) {
    appendInstructionFileIfPresent(*agents_home / "AGENTS.md", seen_paths, max_total_bytes, total_bytes, files);
  } else if (dsh_home.has_value() && !dsh_home->empty()) {
    const auto user_root = dsh_home->parent_path();
    if (!user_root.empty() && user_root != *dsh_home) {
      appendInstructionFileIfPresent(user_root / ".agents" / "AGENTS.md", seen_paths, max_total_bytes, total_bytes, files);
    }
  }

  // 2) 确定工作区向上扫描边界：若外层存在 .git 仓库根则扩展至 git 根，否则停在 workspace_root
  std::error_code ec;
  auto stop_root = std::filesystem::weakly_canonical(workspace_root, ec);
  auto cur = std::filesystem::weakly_canonical(current_dir, ec);
  for (auto probe = stop_root; !probe.empty();) {
    if (std::filesystem::exists(toNativeLongPath(probe / ".git"), ec)) {
      stop_root = probe;
      break;
    }
    const auto parent = probe.parent_path();
    if (parent == probe) break;
    probe = parent;
  }

  std::vector<std::filesystem::path> chain;
  while (!cur.empty()) {
    chain.push_back(cur);
    if (cur == stop_root) break;
    const auto parent = cur.parent_path();
    if (parent == cur) break;
    cur = parent;
  }
  std::reverse(chain.begin(), chain.end());

  // 3) 自顶向下依次读取 AGENTS.md / CLAUDE.md / AGENTS.local.md / CLAUDE.local.md
  static constexpr const char* kCandidates[] = {
      "AGENTS.md", "CLAUDE.md", "AGENTS.local.md", "CLAUDE.local.md"};
  for (const auto& dir : chain) {
    for (const char* name : kCandidates) {
      appendInstructionFileIfPresent(dir / name, seen_paths, max_total_bytes, total_bytes, files);
    }
  }
  return files;
}

}  // namespace dsh::compat
