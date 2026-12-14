#include "compat/tar_gz_archive.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <unordered_set>

namespace dsh::compat {

namespace {

constexpr size_t kTarBlockSize = 512;
constexpr size_t kIoChunkSize = 64u * 1024u;
constexpr uint64_t kMaxMetaPayloadBytes = 1024ULL * 1024ULL;  // PAX / GNU LongName 上限 1 MiB

// 流式 gzip 解压读取器（支持多成员拼接 gzip 流与解压流字节上限防炸弹）
class GzipStreamReader {
public:
  GzipStreamReader() = default;
  ~GzipStreamReader() {
    if (initialized_) inflateEnd(&strm_);
  }
  GzipStreamReader(const GzipStreamReader&) = delete;
  GzipStreamReader& operator=(const GzipStreamReader&) = delete;

  Result<void> open(const std::filesystem::path& path, uint64_t max_stream_bytes) {
    max_stream_bytes_ = max_stream_bytes;
    file_.open(toNativeLongPath(path), std::ios::binary);
    if (!file_.is_open()) {
      return Error::make(ErrorDomain::Io, "TAR_OPEN_FAILED",
                         "Cannot open tar.gz archive: " + utf::wideToUtf8(path.wstring()));
    }
    if (inflateInit2(&strm_, 16 + MAX_WBITS) != Z_OK) {
      return Error::make(ErrorDomain::Internal, "ZLIB_INIT_FAILED", "inflateInit2(gzip) failed");
    }
    initialized_ = true;
    return Result<void>::success();
  }

  // 读取至多 len 字节；正常仅在流末尾且缓冲排空后返回少于 len 的字节数
  Result<size_t> readBytes(uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
      if (out_pos_ < out_len_) {
        const size_t avail = out_len_ - out_pos_;
        const size_t take = std::min(avail, len - got);
        std::memcpy(dst + got, out_buf_.data() + out_pos_, take);
        out_pos_ += take;
        got += take;
        continue;
      }
      if (eof_) break;
      auto fill_res = refill();
      if (!fill_res) return fill_res.error();
    }
    return got;
  }

  Result<void> skipBytes(uint64_t count) {
    uint64_t remaining = count;
    while (remaining > 0) {
      if (out_pos_ < out_len_) {
        const uint64_t avail = static_cast<uint64_t>(out_len_ - out_pos_);
        const uint64_t take = std::min(avail, remaining);
        out_pos_ += static_cast<size_t>(take);
        remaining -= take;
        continue;
      }
      if (eof_) {
        return Error::make(ErrorDomain::Format, "TAR_TRUNCATED", "Unexpected EOF while skipping tar payload");
      }
      auto fill_res = refill();
      if (!fill_res) return fill_res.error();
    }
    return Result<void>::success();
  }

  // 排干剩余 gzip 流直至 Z_STREAM_END，触发 zlib 尾部 CRC32/ISIZE 校验并受 max_stream_bytes_ 约束
  Result<void> drainToEnd() {
    while (!eof_) {
      if (out_pos_ < out_len_) {
        out_pos_ = out_len_;
        continue;
      }
      auto fill_res = refill();
      if (!fill_res) return fill_res.error();
    }
    return Result<void>::success();
  }

private:
  Result<void> refill() {
    out_pos_ = 0;
    out_len_ = 0;
    while (out_len_ == 0 && !eof_) {
      if (strm_.avail_in == 0 && !file_eof_) {
        file_.read(reinterpret_cast<char*>(in_buf_.data()), static_cast<std::streamsize>(in_buf_.size()));
        const std::streamsize n = file_.gcount();
        if (n < 0 || (file_.bad())) {
          return Error::make(ErrorDomain::Io, "TAR_READ_FAILED", "Failed reading gzip stream");
        }
        if (n == 0) {
          file_eof_ = true;
        } else {
          strm_.next_in = in_buf_.data();
          strm_.avail_in = static_cast<uInt>(n);
        }
      }

      strm_.next_out = out_buf_.data();
      strm_.avail_out = static_cast<uInt>(out_buf_.size());
      const int rc = inflate(&strm_, Z_NO_FLUSH);
      if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
        return Error::make(ErrorDomain::Format, "TAR_GZIP_CORRUPT", "Gzip inflate failed");
      }

      const size_t produced = out_buf_.size() - strm_.avail_out;
      if (produced > 0) {
        if (max_stream_bytes_ > 0 &&
            (produced > max_stream_bytes_ || total_inflated_ > max_stream_bytes_ - produced)) {
          return Error::make(ErrorDomain::Format, "TAR_STREAM_TOO_LARGE",
                             "Decompressed tar stream exceeds safety limit");
        }
        total_inflated_ += produced;
        out_len_ = produced;
      }

      if (rc == Z_STREAM_END) {
        // 支持多成员拼接 gzip：补足至至少 2 字节以处理 0x1F/0x8B 跨输入块边界
        while (strm_.avail_in < 2 && !file_eof_) {
          const size_t carry = strm_.avail_in;
          if (carry > 0 && strm_.next_in != in_buf_.data()) {
            std::memmove(in_buf_.data(), strm_.next_in, carry);
          }
          file_.read(reinterpret_cast<char*>(in_buf_.data() + carry),
                     static_cast<std::streamsize>(in_buf_.size() - carry));
          if (file_.bad()) {
            return Error::make(ErrorDomain::Io, "TAR_READ_FAILED", "Failed reading gzip stream");
          }
          const std::streamsize n = file_.gcount();
          if (n <= 0) {
            file_eof_ = true;
            strm_.next_in = in_buf_.data();
            strm_.avail_in = static_cast<uInt>(carry);
            break;
          }
          strm_.next_in = in_buf_.data();
          strm_.avail_in = static_cast<uInt>(carry + static_cast<size_t>(n));
        }
        if (strm_.avail_in > 0) {
          if (strm_.avail_in >= 2 && strm_.next_in[0] == 0x1Fu && strm_.next_in[1] == 0x8Bu) {
            if (inflateReset(&strm_) != Z_OK) {
              return Error::make(ErrorDomain::Internal, "ZLIB_RESET_FAILED", "inflateReset failed");
            }
          } else {
            return Error::make(ErrorDomain::Format, "TAR_GZIP_TRAILING", "Unexpected trailing data after gzip stream");
          }
        } else {
          eof_ = true;
        }
        if (out_len_ > 0) return Result<void>::success();
      } else if (produced == 0 && strm_.avail_in == 0 && file_eof_) {
        return Error::make(ErrorDomain::Format, "TAR_GZIP_TRUNCATED", "Truncated gzip stream");
      }
    }
    return Result<void>::success();
  }

  std::ifstream file_;
  z_stream strm_{};
  bool initialized_ = false;
  bool file_eof_ = false;
  bool eof_ = false;
  uint64_t max_stream_bytes_ = 0;
  uint64_t total_inflated_ = 0;
  std::array<uint8_t, kIoChunkSize> in_buf_{};
  std::array<uint8_t, kIoChunkSize> out_buf_{};
  size_t out_pos_ = 0;
  size_t out_len_ = 0;
};

bool isZeroBlock(const uint8_t block[kTarBlockSize]) noexcept {
  for (size_t i = 0; i < kTarBlockSize; ++i) {
    if (block[i] != 0) return false;
  }
  return true;
}

std::string readCStringField(const uint8_t* field, size_t max_len) {
  size_t len = 0;
  while (len < max_len && field[len] != 0) ++len;
  return std::string(reinterpret_cast<const char*>(field), len);
}

// 解析 tar 八进制字段或 GNU base-256 大端无符号整数字段
bool parseTarNumber(const uint8_t* field, size_t len, uint64_t& out) noexcept {
  out = 0;
  if (len == 0) return false;
  if ((field[0] & 0x80u) != 0) {
    if (field[0] == 0xFFu) return false;  // 拒绝负数 base-256 编码
    uint64_t val = static_cast<uint64_t>(field[0] & 0x7Fu);
    for (size_t i = 1; i < len; ++i) {
      if (val > (std::numeric_limits<uint64_t>::max() >> 8)) return false;
      val = (val << 8) | static_cast<uint64_t>(field[i]);
    }
    out = val;
    return true;
  }

  size_t i = 0;
  while (i < len && (field[i] == ' ' || field[i] == 0)) ++i;
  if (i == len) return true;  // 全空视作 0
  uint64_t val = 0;
  bool saw_digit = false;
  for (; i < len; ++i) {
    const uint8_t c = field[i];
    if (c == 0 || c == ' ') break;
    if (c < '0' || c > '7') return false;
    saw_digit = true;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (val > (std::numeric_limits<uint64_t>::max() - digit) / 8ULL) return false;
    val = val * 8ULL + digit;
  }
  if (!saw_digit) return false;
  out = val;
  return true;
}

bool verifyTarHeaderChecksum(const uint8_t hdr[kTarBlockSize]) noexcept {
  uint64_t expected = 0;
  if (!parseTarNumber(hdr + 148, 8, expected)) return false;
  uint64_t unsigned_sum = 0;
  int64_t signed_sum = 0;
  for (size_t i = 0; i < kTarBlockSize; ++i) {
    const uint8_t b = (i >= 148 && i < 156) ? static_cast<uint8_t>(' ') : hdr[i];
    unsigned_sum += b;
    signed_sum += static_cast<int8_t>(b);
  }
  return expected == unsigned_sum ||
         (signed_sum >= 0 && expected == static_cast<uint64_t>(signed_sum));
}

struct PaxOverrides {
  std::optional<std::string> path;
  std::optional<uint64_t> size;
};

// 解析 PAX 扩展头（格式：`<decimal_len> <key>=<value>\n`），仅采纳 path 与 size 字段
bool parsePaxRecords(std::string_view payload, PaxOverrides& out) {
  size_t pos = 0;
  while (pos < payload.size()) {
    const size_t sp = payload.find(' ', pos);
    if (sp == std::string_view::npos || sp == pos) return false;
    uint64_t rec_len = 0;
    for (size_t i = pos; i < sp; ++i) {
      const char c = payload[i];
      if (c < '0' || c > '9') return false;
      const uint64_t d = static_cast<uint64_t>(c - '0');
      if (rec_len > (std::numeric_limits<uint64_t>::max() - d) / 10ULL) return false;
      rec_len = rec_len * 10ULL + d;
    }
    if (rec_len < static_cast<uint64_t>(sp - pos + 2) ||
        rec_len > static_cast<uint64_t>(payload.size() - pos)) {
      return false;
    }
    const std::string_view rec = payload.substr(pos, static_cast<size_t>(rec_len));
    if (rec.back() != '\n') return false;
    const std::string_view kv = rec.substr(sp - pos + 1, rec.size() - (sp - pos + 1) - 1);
    const size_t eq = kv.find('=');
    if (eq == std::string_view::npos) return false;
    const std::string_view key = kv.substr(0, eq);
    const std::string_view val = kv.substr(eq + 1);
    if (key == "path") {
      out.path = std::string(val);
    } else if (key == "size") {
      if (val.empty()) return false;
      uint64_t parsed_sz = 0;
      for (char c : val) {
        if (c < '0' || c > '9') return false;
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (parsed_sz > (std::numeric_limits<uint64_t>::max() - d) / 10ULL) return false;
        parsed_sz = parsed_sz * 10ULL + d;
      }
      out.size = parsed_sz;
    }
    pos += static_cast<size_t>(rec_len);
  }
  return true;
}

// 拆分并严格校验归档路径：禁止空路径、反斜杠、盘符冒号、空段、"."、".." 与绝对路径
bool splitSafeTarPath(std::string_view raw, std::vector<std::string>& out_segments) {
  out_segments.clear();
  if (raw.empty()) return false;
  if (raw.find('\0') != std::string_view::npos ||
      raw.find('\\') != std::string_view::npos ||
      raw.find(':') != std::string_view::npos ||
      raw.front() == '/') {
    return false;
  }
  std::string_view trimmed = raw;
  if (trimmed.back() == '/') trimmed.remove_suffix(1);
  if (trimmed.empty()) return false;

  size_t pos = 0;
  while (pos <= trimmed.size()) {
    const size_t sl = trimmed.find('/', pos);
    const std::string_view seg =
        (sl == std::string_view::npos) ? trimmed.substr(pos) : trimmed.substr(pos, sl - pos);
    if (seg.empty() || seg == "." || seg == "..") return false;
    out_segments.emplace_back(seg);
    if (sl == std::string_view::npos) break;
    pos = sl + 1;
  }
  return !out_segments.empty();
}

std::string joinSegments(const std::vector<std::string>& segs, size_t start_idx) {
  std::string out;
  for (size_t i = start_idx; i < segs.size(); ++i) {
    if (i > start_idx) out.push_back('/');
    out.append(segs[i]);
  }
  return out;
}

bool matchesPrefixPattern(std::string_view rel, std::string_view prefix) noexcept {
  if (prefix.empty()) return false;
  if (prefix.back() == '/') return rel.starts_with(prefix);
  return rel == prefix || (rel.size() > prefix.size() && rel.starts_with(prefix) && rel[prefix.size()] == '/');
}

bool shouldKeepPath(std::string_view rel, const TarGzExtractOptions& opts) {
  if (opts.single_file_remap.has_value()) {
    return rel == opts.single_file_remap->entry_path;
  }
  for (const auto& ex : opts.exclude_paths) {
    if (ex.empty()) continue;
    if (ex.back() == '/') {
      if (rel.starts_with(ex)) return false;
    } else if (rel == ex) {
      return false;
    }
  }
  if (opts.include_prefixes.empty() && opts.include_exact_files.empty()) {
    return true;
  }
  for (const auto& exact : opts.include_exact_files) {
    if (rel == exact) return true;
  }
  for (const auto& pref : opts.include_prefixes) {
    if (matchesPrefixPattern(rel, pref)) return true;
  }
  return false;
}

Result<std::string> readMetaPayload(GzipStreamReader& reader, uint64_t size) {
  if (size > kMaxMetaPayloadBytes) {
    return Error::make(ErrorDomain::Format, "TAR_META_TOO_LARGE", "Tar metadata header exceeds 1 MiB limit");
  }
  std::string buf(static_cast<size_t>(size), '\0');
  if (size > 0) {
    auto got = reader.readBytes(reinterpret_cast<uint8_t*>(buf.data()), buf.size());
    if (!got) return got.error();
    if (got.value() != buf.size()) {
      return Error::make(ErrorDomain::Format, "TAR_TRUNCATED", "Truncated tar metadata payload");
    }
  }
  const uint64_t pad = (kTarBlockSize - (size % kTarBlockSize)) % kTarBlockSize;
  if (pad > 0) {
    if (auto sr = reader.skipBytes(pad); !sr) return sr.error();
  }
  return buf;
}

struct ExtractedFileRecord {
  std::string rel_path;
  std::filesystem::path dest_path;
  uint64_t size = 0;
};

// 对齐原版 upstream-skills/src/archive.ts：按路径字典序流式喂入 `path + "\0" + size + "\0"` + 文件字节计算 SHA-256
Result<std::string> computeContentSha256(std::vector<ExtractedFileRecord>& files) {
  std::sort(files.begin(), files.end(), [](const ExtractedFileRecord& a, const ExtractedFileRecord& b) {
    return a.rel_path < b.rel_path;
  });

  crypto::Sha256 hasher;
  std::array<uint8_t, kIoChunkSize> buf{};
  for (const auto& f : files) {
    std::string header;
    header.reserve(f.rel_path.size() + 32);
    header.append(f.rel_path);
    header.push_back('\0');
    header.append(std::to_string(f.size));
    header.push_back('\0');
    hasher.update(header);

    if (f.size == 0) continue;
    std::ifstream in(toNativeLongPath(f.dest_path), std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "TAR_DIGEST_READ_FAILED",
                         "Cannot reopen extracted file for SHA-256: " + f.rel_path);
    }
    uint64_t remaining = f.size;
    while (remaining > 0) {
      const size_t step = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
      in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(step));
      if (static_cast<size_t>(in.gcount()) != step) {
        return Error::make(ErrorDomain::Io, "TAR_DIGEST_READ_FAILED",
                           "Short read while hashing extracted file: " + f.rel_path);
      }
      hasher.update(std::span<const uint8_t>(buf.data(), step));
      remaining -= step;
    }
  }
  return crypto::toHexLower(hasher.finalize());
}

}  // namespace

Result<void> TarGzArchive::extractFiltered(
    const std::filesystem::path& tar_gz_path,
    const std::filesystem::path& target_dir,
    const TarGzExtractOptions& options,
    std::string* out_content_sha256) {
  GzipStreamReader reader;
  if (auto r = reader.open(tar_gz_path, options.max_stream_bytes); !r) return r.error();

  if (!options.single_file_remap.has_value() && !target_dir.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(toNativeLongPath(target_dir), ec);
    if (ec) {
      return Error::make(ErrorDomain::Io, "TAR_MKDIR_FAILED", ec.message());
    }
  }

  PaxOverrides global_pax;
  PaxOverrides next_pax;
  std::optional<std::string> gnu_long_name;
  std::string top_dir;
  size_t entry_count = 0;
  uint64_t kept_bytes = 0;
  std::unordered_set<std::string> seen_kept;
  std::vector<ExtractedFileRecord> extracted_files;
  std::array<uint8_t, kIoChunkSize> io_buf{};

  while (true) {
    uint8_t hdr[kTarBlockSize]{};
    auto got = reader.readBytes(hdr, kTarBlockSize);
    if (!got) return got.error();
    if (got.value() == 0) break;
    if (got.value() != kTarBlockSize) {
      return Error::make(ErrorDomain::Format, "TAR_TRUNCATED_HEADER", "Truncated tar header block");
    }
    if (isZeroBlock(hdr)) {
      // 标准 tar 结束块后继续排干 gzip 流直至 Z_STREAM_END，确保 zlib 校验尾部 CRC32/ISIZE
      if (auto dr = reader.drainToEnd(); !dr) return dr.error();
      break;
    }
    if (!verifyTarHeaderChecksum(hdr)) {
      return Error::make(ErrorDomain::Format, "TAR_BAD_CHECKSUM", "Invalid tar header checksum");
    }

    uint64_t hdr_size = 0;
    if (!parseTarNumber(hdr + 124, 12, hdr_size)) {
      return Error::make(ErrorDomain::Format, "TAR_BAD_SIZE", "Invalid tar entry size field");
    }
    uint64_t mode = 0;
    parseTarNumber(hdr + 100, 8, mode);
    const char typeflag = static_cast<char>(hdr[156]);

    // 先消费 PAX / GNU 元数据头（不计入真实文件条目与单顶层目录校验，兼容 GitHub pax_global_header）
    if (typeflag == 'x' || typeflag == 'g') {
      auto meta = readMetaPayload(reader, hdr_size);
      if (!meta) return meta.error();
      PaxOverrides& dst = (typeflag == 'x') ? next_pax : global_pax;
      if (!parsePaxRecords(meta.value(), dst)) {
        return Error::make(ErrorDomain::Format, "TAR_BAD_PAX", "Malformed PAX extended header");
      }
      continue;
    }
    if (typeflag == 'L' || typeflag == 'K') {
      auto meta = readMetaPayload(reader, hdr_size);
      if (!meta) return meta.error();
      if (typeflag == 'L') {
        std::string nm = std::move(meta.value());
        while (!nm.empty() && nm.back() == '\0') nm.pop_back();
        gnu_long_name = std::move(nm);
      }
      continue;
    }

    ++entry_count;
    if (entry_count > options.max_entries) {
      return Error::make(ErrorDomain::Format, "TAR_TOO_MANY_ENTRIES", "Archive exceeds entry count limit");
    }

    std::string raw_path;
    if (next_pax.path.has_value()) {
      raw_path = std::move(*next_pax.path);
    } else if (gnu_long_name.has_value()) {
      raw_path = std::move(*gnu_long_name);
    } else {
      const std::string name = readCStringField(hdr, 100);
      std::string prefix;
      if (std::memcmp(hdr + 257, "ustar", 5) == 0) {
        prefix = readCStringField(hdr + 345, 155);
      }
      raw_path = prefix.empty() ? name : (prefix + "/" + name);
    }

    const uint64_t entry_size =
        next_pax.size.has_value() ? *next_pax.size : (global_pax.size.has_value() ? *global_pax.size : hdr_size);
    next_pax = {};
    gnu_long_name.reset();

    std::vector<std::string> segs;
    if (!splitSafeTarPath(raw_path, segs)) {
      return Error::make(ErrorDomain::Sandbox, "TAR_UNSAFE_PATH", "Unsafe path in tar archive: " + raw_path);
    }

    std::string rel_path;
    if (options.strip_single_top_dir) {
      if (top_dir.empty()) {
        top_dir = segs[0];
      } else if (segs[0] != top_dir) {
        return Error::make(ErrorDomain::Sandbox, "TAR_MULTIPLE_TOP_DIRS",
                           "Archive contains entry outside top-level directory " + top_dir + ": " + raw_path);
      }
      rel_path = joinSegments(segs, 1);
    } else {
      rel_path = joinSegments(segs, 0);
    }

    const uint64_t pad = (kTarBlockSize - (entry_size % kTarBlockSize)) % kTarBlockSize;
    auto skipEntryPayload = [&]() -> Result<void> {
      if (entry_size == 0) return Result<void>::success();
      if (entry_size > std::numeric_limits<uint64_t>::max() - pad) {
        return Error::make(ErrorDomain::Format, "TAR_BAD_SIZE", "Entry size overflow");
      }
      return reader.skipBytes(entry_size + pad);
    };

    // 跳过目录条目（带溢出保护）
    if (typeflag == '5') {
      if (auto sr = skipEntryPayload(); !sr) return sr.error();
      continue;
    }
    if (options.strip_single_top_dir && rel_path.empty()) {
      return Error::make(ErrorDomain::Sandbox, "TAR_TOP_LEVEL_FILE",
                         "Archive contains file at top level instead of inside directory: " + raw_path);
    }
    // 未命中过滤规则的条目（含归档无关路径中的软/硬链）直接跳过；命中条目严格仅放行常规文件
    if (!shouldKeepPath(rel_path, options)) {
      if (auto sr = skipEntryPayload(); !sr) return sr.error();
      continue;
    }
    if (typeflag != '0' && typeflag != '\0' && typeflag != '7') {
      return Error::make(ErrorDomain::Sandbox, "TAR_UNSAFE_ENTRY_TYPE",
                         "Archive entry is not a regular file: " + raw_path);
    }

    if (!seen_kept.insert(rel_path).second) {
      return Error::make(ErrorDomain::Format, "TAR_DUPLICATE_ENTRY",
                         "Duplicate kept file in archive: " + rel_path);
    }
    if (entry_size > options.max_total_bytes || kept_bytes > options.max_total_bytes - entry_size) {
      return Error::make(ErrorDomain::Format, "TAR_TOTAL_TOO_LARGE",
                         "Extracted files exceed max_total_bytes limit");
    }
    kept_bytes += entry_size;

    const std::filesystem::path dest_path =
        options.single_file_remap.has_value()
            ? options.single_file_remap->dest_file
            : (target_dir / std::filesystem::path(utf::utf8ToWide(rel_path)));
    std::error_code ec;
    if (!dest_path.parent_path().empty()) {
      std::filesystem::create_directories(toNativeLongPath(dest_path.parent_path()), ec);
      if (ec) {
        return Error::make(ErrorDomain::Io, "TAR_MKDIR_FAILED", ec.message());
      }
    }

    std::ofstream fout(toNativeLongPath(dest_path), std::ios::binary | std::ios::trunc);
    if (!fout.is_open()) {
      return Error::make(ErrorDomain::Io, "TAR_WRITE_FAILED",
                         "Cannot create extracted file: " + rel_path);
    }
    uint64_t remaining = entry_size;
    while (remaining > 0) {
      const size_t step = static_cast<size_t>(std::min<uint64_t>(remaining, io_buf.size()));
      auto chunk = reader.readBytes(io_buf.data(), step);
      if (!chunk) {
        fout.close();
        std::filesystem::remove(toNativeLongPath(dest_path), ec);
        return chunk.error();
      }
      if (chunk.value() != step) {
        fout.close();
        std::filesystem::remove(toNativeLongPath(dest_path), ec);
        return Error::make(ErrorDomain::Format, "TAR_TRUNCATED_DATA",
                           "Truncated file payload in archive: " + rel_path);
      }
      fout.write(reinterpret_cast<const char*>(io_buf.data()), static_cast<std::streamsize>(step));
      if (!fout) {
        fout.close();
        std::filesystem::remove(toNativeLongPath(dest_path), ec);
        return Error::make(ErrorDomain::Io, "TAR_WRITE_FAILED",
                           "Failed writing extracted file: " + rel_path);
      }
      remaining -= step;
    }
    fout.close();
    if (!fout) {
      std::filesystem::remove(toNativeLongPath(dest_path), ec);
      return Error::make(ErrorDomain::Io, "TAR_WRITE_FAILED",
                         "Failed finalizing extracted file: " + rel_path);
    }

    if (pad > 0) {
      if (auto sr = reader.skipBytes(pad); !sr) return sr.error();
    }

#if !defined(_WIN32)
    if (options.single_file_remap.has_value() && options.single_file_remap->chmod_executable) {
      std::filesystem::permissions(
          dest_path,
          std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
              std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
              std::filesystem::perms::others_exec,
          std::filesystem::perm_options::replace, ec);
    } else if ((mode & 0111u) != 0) {
      std::filesystem::permissions(
          dest_path,
          std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
              std::filesystem::perms::others_exec,
          std::filesystem::perm_options::add, ec);
    }
#else
    (void)mode;
#endif

    extracted_files.push_back({rel_path, dest_path, entry_size});
  }

  if (options.single_file_remap.has_value() &&
      !seen_kept.contains(options.single_file_remap->entry_path)) {
    return Error::make(ErrorDomain::Format, "TAR_ENTRY_NOT_FOUND",
                       "Target entry not found in archive: " + options.single_file_remap->entry_path);
  }
  for (const auto& req : options.required_files) {
    if (!seen_kept.contains(req)) {
      return Error::make(ErrorDomain::Format, "TAR_REQUIRED_FILE_MISSING",
                         "Required file missing from archive: " + req);
    }
  }

  if (out_content_sha256 != nullptr) {
    auto digest = computeContentSha256(extracted_files);
    if (!digest) return digest.error();
    *out_content_sha256 = std::move(digest.value());
  }

  return Result<void>::success();
}

}  // namespace dsh::compat
