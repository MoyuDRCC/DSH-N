#include "compat/zip_archive.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>
#include <thread>
#include <unordered_set>
#include <utility>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace dsh::compat {

namespace {

constexpr uint16_t kZipUtf8Flag = 0x0800u;
constexpr uint16_t kZipDosTimeZero = 0x0000u;
constexpr uint16_t kZipDosDate1980 = 0x0021u;  // 最小合法 DOS 日期：1980-01-01
constexpr size_t kZipChunkBytes = 64u * 1024u;
constexpr uint32_t kSigLocalHeader = 0x04034B50u;
constexpr uint32_t kSigCentralDir = 0x02014B50u;
constexpr uint32_t kSigEocd = 0x06054B50u;
constexpr uint32_t kSigZip64Eocd = 0x06064B50u;
constexpr uint32_t kSigZip64Locator = 0x07064B50u;

// 识别 Unix 符号链接条目（外部属性高 16 位文件模式 S_IFLNK == 0120000 == 0xA000）
constexpr bool isUnixSymlinkAttr(uint32_t ext_attr) noexcept {
  return ((ext_attr >> 16) & 0xF000u) == 0xA000u;
}

uint16_t readLe16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t readLe32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readLe64(const uint8_t* p) noexcept {
  return static_cast<uint64_t>(readLe32(p)) | (static_cast<uint64_t>(readLe32(p + 4)) << 32);
}

void writeLe16(std::string& out, uint16_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8) & 0xFFu));
}

void writeLe32(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8) & 0xFFu));
  out.push_back(static_cast<char>((v >> 16) & 0xFFu));
  out.push_back(static_cast<char>((v >> 24) & 0xFFu));
}

void writeLe64(std::string& out, uint64_t v) {
  writeLe32(out, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
  writeLe32(out, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}

// 校验 ZIP 相对路径合法性，禁止盘符、绝对路径、反斜杠与 .. 路径穿越
bool isSafeZipRelPath(std::string_view raw, bool& is_dir) {
  is_dir = (!raw.empty() && raw.back() == '/');
  if (raw.empty() || raw.front() == '/' || raw.find('\\') != std::string_view::npos ||
      raw.find(':') != std::string_view::npos || raw.find('\0') != std::string_view::npos) {
    return false;
  }
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t sl = raw.find('/', pos);
    const std::string_view seg = (sl == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, sl - pos);
    if (seg == "." || seg == "..") return false;
    if (seg.empty() && sl != raw.size() - 1) return false;
    if (sl == std::string_view::npos) break;
    pos = sl + 1;
  }
  return true;
}

bool readAtOffset(std::ifstream& file, uint64_t offset, uint8_t* dst, size_t len) {
  file.clear();
  file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  if (!file) return false;
  if (len == 0) return true;
  file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(len));
  return static_cast<size_t>(file.gcount()) == len;
}

// 解析 ZIP64 扩展块（header id == 0x0001），按标准顺序补全 0xFFFFFFFF 哨兵字段
bool applyZip64ExtraField(std::span<const uint8_t> extra,
                          uint64_t& uncomp_sz,
                          uint64_t& comp_sz,
                          uint64_t& local_off) {
  size_t pos = 0;
  while (pos + 4 <= extra.size()) {
    const uint16_t tag = readLe16(extra.data() + pos);
    const uint16_t sz = readLe16(extra.data() + pos + 2);
    pos += 4;
    if (pos + sz > extra.size()) return false;
    if (tag == 0x0001u) {
      size_t cur = pos;
      const size_t end = pos + sz;
      if (uncomp_sz == 0xFFFFFFFFULL) {
        if (cur + 8 > end) return false;
        uncomp_sz = readLe64(extra.data() + cur);
        cur += 8;
      }
      if (comp_sz == 0xFFFFFFFFULL) {
        if (cur + 8 > end) return false;
        comp_sz = readLe64(extra.data() + cur);
        cur += 8;
      }
      if (local_off == 0xFFFFFFFFULL) {
        if (cur + 8 > end) return false;
        local_off = readLe64(extra.data() + cur);
        cur += 8;
      }
      return true;
    }
    pos += sz;
  }
  return uncomp_sz != 0xFFFFFFFFULL && comp_sz != 0xFFFFFFFFULL && local_off != 0xFFFFFFFFULL;
}

}  // namespace

bool isPrecompressedZipPath(std::string_view path) noexcept {
  const size_t slash = path.find_last_of("/\\");
  const std::string_view leaf = (slash == std::string_view::npos) ? path : path.substr(slash + 1);
  const size_t dot = leaf.rfind('.');
  if (dot == std::string_view::npos || dot + 1 >= leaf.size()) return false;
  const std::string_view raw_ext = leaf.substr(dot);
  if (raw_ext.size() > 8) return false;
  char buf[8];
  for (size_t i = 0; i < raw_ext.size(); ++i) {
    const char c = raw_ext[i];
    buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
  }
  const std::string_view ext(buf, raw_ext.size());
  return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif" ||
         ext == ".avif" || ext == ".zip" || ext == ".gz" || ext == ".zst" || ext == ".7z" ||
         ext == ".xz" || ext == ".bz2" || ext == ".br" || ext == ".mp4" || ext == ".mp3" ||
         ext == ".pdf" || ext == ".dshn" || ext == ".xlsx" || ext == ".docx" || ext == ".pptx";
}

Result<ZipFileReader> ZipFileReader::open(const std::filesystem::path& zip_path, ZipLimits limits) {
  std::error_code ec;
  const auto native_path = toNativeLongPath(zip_path);
  const uint64_t fsize = std::filesystem::file_size(native_path, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "ZIP_STAT_FAILED",
                       "Cannot access archive: " + utf::wideToUtf8(zip_path.wstring()));
  }
  if (fsize < 22) {
    return Error::make(ErrorDomain::Format, "ZIP_TOO_SMALL", "File is not a valid ZIP archive");
  }
  if (fsize > limits.max_archive_bytes) {
    return Error::make(ErrorDomain::Format, "ZIP_TOO_LARGE", "Archive exceeds size limit");
  }

  ZipFileReader reader;
  reader.file_.open(native_path, std::ios::binary);
  if (!reader.file_.is_open()) {
    return Error::make(ErrorDomain::Io, "ZIP_OPEN_FAILED",
                       "Cannot open archive: " + utf::wideToUtf8(zip_path.wstring()));
  }
  reader.file_size_ = fsize;
  reader.limits_ = limits;

  // 仅读取文件尾部至多 65557 字节定位 EOCD，支持最大 5 GiB 归档零整包读入内存
  const uint64_t tail_len = std::min<uint64_t>(fsize, 65535ULL + 22ULL);
  const uint64_t tail_start = fsize - tail_len;
  std::vector<uint8_t> tail(static_cast<size_t>(tail_len));
  if (!readAtOffset(reader.file_, tail_start, tail.data(), tail.size())) {
    return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed reading ZIP trailer");
  }

  size_t eocd_rel = SIZE_MAX;
  for (size_t pos = tail.size() - 22;; --pos) {
    if (readLe32(tail.data() + pos) == kSigEocd) {
      const uint16_t comment_len = readLe16(tail.data() + pos + 20);
      if (pos + 22 + comment_len == tail.size()) {
        eocd_rel = pos;
        break;
      }
    }
    if (pos == 0) break;
  }
  if (eocd_rel == SIZE_MAX) {
    return Error::make(ErrorDomain::Format, "ZIP_NO_EOCD", "ZIP central directory header not found");
  }

  const uint64_t eocd_abs = tail_start + eocd_rel;
  uint64_t total_entries = readLe16(tail.data() + eocd_rel + 10);
  uint64_t cd_size = readLe32(tail.data() + eocd_rel + 12);
  uint64_t cd_offset = readLe32(tail.data() + eocd_rel + 16);

  // 若存在 ZIP64 EOCD Locator（位于 EOCD 前 20 字节），升级为 64 位中央目录边界与条目数
  if (eocd_abs >= 20) {
    uint8_t loc[20]{};
    if (readAtOffset(reader.file_, eocd_abs - 20, loc, sizeof(loc)) && readLe32(loc) == kSigZip64Locator) {
      const uint64_t z64_off = readLe64(loc + 8);
      if (z64_off <= fsize && fsize - z64_off >= 56) {
        uint8_t z64[56]{};
        if (!readAtOffset(reader.file_, z64_off, z64, sizeof(z64)) || readLe32(z64) != kSigZip64Eocd) {
          return Error::make(ErrorDomain::Format, "ZIP64_BAD_EOCD", "Corrupt ZIP64 EOCD record");
        }
        const uint64_t z64_entries = readLe64(z64 + 32);
        const uint64_t z64_cd_size = readLe64(z64 + 40);
        const uint64_t z64_cd_off = readLe64(z64 + 48);
        if (total_entries == 0xFFFFu) total_entries = z64_entries;
        if (cd_size == 0xFFFFFFFFu) cd_size = z64_cd_size;
        if (cd_offset == 0xFFFFFFFFu) cd_offset = z64_cd_off;
      }
    }
  }

  if (total_entries > limits.max_entries) {
    return Error::make(ErrorDomain::Format, "ZIP_TOO_MANY_ENTRIES", "Archive has too many entries");
  }
  // 限制中央目录自身大小不超过 128 MiB，防止畸形头分配巨量内存
  if (cd_size > 128ULL * 1024ULL * 1024ULL || cd_offset > fsize || cd_size > fsize - cd_offset) {
    return Error::make(ErrorDomain::Format, "ZIP_CORRUPT_CD", "ZIP central directory out of bounds");
  }

  std::vector<uint8_t> cd(static_cast<size_t>(cd_size));
  if (!readAtOffset(reader.file_, cd_offset, cd.data(), cd.size())) {
    return Error::make(ErrorDomain::Io, "ZIP_READ_CD_FAILED", "Failed reading ZIP central directory");
  }

  reader.entries_.reserve(static_cast<size_t>(std::min<uint64_t>(total_entries, limits.max_entries)));
  uint64_t total_declared_uncomp = 0;
  size_t cur = 0;
  while (cur + 46 <= cd.size()) {
    if (readLe32(cd.data() + cur) != kSigCentralDir) {
      return Error::make(ErrorDomain::Format, "ZIP_BAD_CD_SIG", "Invalid ZIP central directory entry");
    }
    const uint16_t flags = readLe16(cd.data() + cur + 8);
    if ((flags & 0x0001u) != 0) {
      return Error::make(ErrorDomain::Format, "ZIP_ENCRYPTED", "Encrypted ZIP archives are not supported");
    }
    const uint16_t method = readLe16(cd.data() + cur + 10);
    const uint32_t crc = readLe32(cd.data() + cur + 16);
    uint64_t comp_sz = readLe32(cd.data() + cur + 20);
    uint64_t uncomp_sz = readLe32(cd.data() + cur + 24);
    const uint16_t name_len = readLe16(cd.data() + cur + 28);
    const uint16_t extra_len = readLe16(cd.data() + cur + 30);
    const uint16_t cmt_len = readLe16(cd.data() + cur + 32);
    const uint32_t ext_attr = readLe32(cd.data() + cur + 38);
    uint64_t loc_off = readLe32(cd.data() + cur + 42);
    const size_t next = cur + 46u + name_len + extra_len + cmt_len;
    if (next > cd.size()) {
      return Error::make(ErrorDomain::Format, "ZIP_TRUNCATED_CD", "Truncated ZIP central directory");
    }

    if (uncomp_sz == 0xFFFFFFFFULL || comp_sz == 0xFFFFFFFFULL || loc_off == 0xFFFFFFFFULL) {
      std::span<const uint8_t> extra_span(cd.data() + cur + 46u + name_len, extra_len);
      if (!applyZip64ExtraField(extra_span, uncomp_sz, comp_sz, loc_off)) {
        return Error::make(ErrorDomain::Format, "ZIP64_BAD_EXTRA", "Invalid ZIP64 extra field in central directory");
      }
    }

    std::string name(reinterpret_cast<const char*>(cd.data() + cur + 46u), name_len);
    for (char& ch : name) {
      if (ch == '\\') ch = '/';
    }
    bool is_dir = false;
    if (!isSafeZipRelPath(name, is_dir)) {
      return Error::make(ErrorDomain::Sandbox, "ZIP_UNSAFE_PATH", "Unsafe entry path in archive: " + name);
    }
    if (isUnixSymlinkAttr(ext_attr)) {
      return Error::make(ErrorDomain::Sandbox, "ZIP_SYMLINK_FORBIDDEN",
                         "Symbolic link entry is not allowed in archive: " + name);
    }
    if (reader.entries_.size() >= limits.max_entries) {
      return Error::make(ErrorDomain::Format, "ZIP_TOO_MANY_ENTRIES", "Archive has too many entries");
    }
    if (method != 0 && method != 8) {
      return Error::make(ErrorDomain::Format, "ZIP_UNSUPPORTED_METHOD", "Unsupported compression method in: " + name);
    }
    if (method == 0 && comp_sz != uncomp_sz) {
      return Error::make(ErrorDomain::Format, "ZIP_STORE_MISMATCH", "Stored entry size mismatch: " + name);
    }
    if (uncomp_sz > limits.max_single_bytes || comp_sz > limits.max_single_bytes) {
      return Error::make(ErrorDomain::Format, "ZIP_ENTRY_TOO_LARGE", "Entry exceeds single-file limit: " + name);
    }
    if (uncomp_sz > limits.max_total_bytes || total_declared_uncomp > limits.max_total_bytes - uncomp_sz) {
      return Error::make(ErrorDomain::Format, "ZIP_TOTAL_TOO_LARGE", "Archive uncompressed size exceeds limit");
    }
    total_declared_uncomp += uncomp_sz;
    if (loc_off >= fsize) {
      return Error::make(ErrorDomain::Format, "ZIP_BAD_LOCAL_HDR", "Local header offset out of bounds");
    }

    const size_t idx = reader.entries_.size();
    if (!reader.index_by_name_.emplace(name, idx).second) {
      return Error::make(ErrorDomain::Format, "ZIP_DUPLICATE_ENTRY", "Duplicate entry in archive: " + name);
    }
    reader.entries_.push_back({std::move(name), method, crc, comp_sz, uncomp_sz, ext_attr, loc_off});
    cur = next;
  }

  return reader;
}

const ZipEntryInfo* ZipFileReader::findEntry(std::string_view normalized_name) const noexcept {
  auto it = index_by_name_.find(std::string(normalized_name));
  if (it == index_by_name_.end() || it->second >= entries_.size()) return nullptr;
  return &entries_[it->second];
}

template <typename SinkFn>
Result<void> ZipFileReader::streamEntryToSink(const ZipEntryInfo& e, SinkFn&& sink) {
  if (isUnixSymlinkAttr(e.ext_attr)) {
    return Error::make(ErrorDomain::Sandbox, "ZIP_SYMLINK_FORBIDDEN",
                       "Symbolic link entry is not allowed in archive: " + e.name);
  }
  if (e.comp_size > limits_.max_single_bytes || e.uncomp_size > limits_.max_single_bytes) {
    return Error::make(ErrorDomain::Format, "ZIP_ENTRY_TOO_LARGE", "Entry exceeds single-file limit: " + e.name);
  }
  if (e.local_hdr_offset > file_size_ || file_size_ - e.local_hdr_offset < 30u) {
    return Error::make(ErrorDomain::Format, "ZIP_BAD_LOCAL_HDR", "Local header out of bounds");
  }
  uint8_t lh[30]{};
  if (!readAtOffset(file_, e.local_hdr_offset, lh, sizeof(lh))) {
    return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed reading local header: " + e.name);
  }
  if (readLe32(lh) != kSigLocalHeader) {
    return Error::make(ErrorDomain::Format, "ZIP_BAD_LOCAL_SIG", "Invalid local header signature");
  }
  const uint16_t name_len = readLe16(lh + 26);
  const uint16_t extra_len = readLe16(lh + 28);
  const uint64_t data_off = e.local_hdr_offset + 30ULL + name_len + extra_len;
  if (data_off > file_size_ || e.comp_size > file_size_ - data_off) {
    return Error::make(ErrorDomain::Format, "ZIP_TRUNCATED_DATA", "Entry payload truncated: " + e.name);
  }

  uint64_t entry_written = 0;
  uLong running_crc = crc32(0L, Z_NULL, 0);

  if (e.method == 0) {
    if (e.comp_size != e.uncomp_size) {
      return Error::make(ErrorDomain::Format, "ZIP_STORE_MISMATCH", "Stored entry size mismatch: " + e.name);
    }
    if (e.uncomp_size > limits_.max_total_bytes ||
        cumulative_uncompressed_ > limits_.max_total_bytes - e.uncomp_size) {
      return Error::make(ErrorDomain::Format, "ZIP_QUOTA_EXCEEDED", "Uncompressed archive size exceeds quota");
    }
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(data_off), std::ios::beg);
    if (!file_) {
      return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed seeking stored entry: " + e.name);
    }
    std::vector<uint8_t> buf(kZipChunkBytes);
    uint64_t remaining = e.uncomp_size;
    while (remaining > 0) {
      const size_t step = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
      file_.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(step));
      if (static_cast<size_t>(file_.gcount()) != step) {
        return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed reading stored entry: " + e.name);
      }
      entry_written += step;
      cumulative_uncompressed_ += step;
      if (limits_.verify_crc) {
        running_crc = crc32(running_crc, buf.data(), static_cast<uInt>(step));
      }
      if (auto sr = sink(buf.data(), step); !sr) return sr.error();
      remaining -= step;
    }
  } else {
    z_stream strm{};
    if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
      return Error::make(ErrorDomain::Internal, "ZLIB_INIT_FAILED", "inflateInit2 failed");
    }
    struct Guard {
      z_stream* s;
      ~Guard() { inflateEnd(s); }
    } guard{&strm};

    // 单次 seek 定位后按 64 KiB 堆缓冲流式解压并同步累加 CRC32，避免大块栈帧分配
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(data_off), std::ios::beg);
    if (!file_) {
      return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed seeking compressed entry: " + e.name);
    }

    std::vector<uint8_t> in_buf(kZipChunkBytes);
    std::vector<uint8_t> out_buf(kZipChunkBytes);
    uint64_t remaining_in = e.comp_size;
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
      if (strm.avail_in == 0 && remaining_in > 0) {
        const size_t to_read = static_cast<size_t>(std::min<uint64_t>(remaining_in, in_buf.size()));
        file_.read(reinterpret_cast<char*>(in_buf.data()), static_cast<std::streamsize>(to_read));
        if (static_cast<size_t>(file_.gcount()) != to_read) {
          return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed reading compressed entry: " + e.name);
        }
        remaining_in -= to_read;
        strm.next_in = in_buf.data();
        strm.avail_in = static_cast<uInt>(to_read);
      }
      strm.next_out = out_buf.data();
      strm.avail_out = static_cast<uInt>(out_buf.size());
      rc = inflate(&strm, Z_NO_FLUSH);
      if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
        return Error::make(ErrorDomain::Format, "ZIP_INFLATE_FAILED", "Deflate decode failed for: " + e.name);
      }
      const size_t produced = out_buf.size() - strm.avail_out;
      if (produced == 0 && rc != Z_STREAM_END && remaining_in == 0) {
        return Error::make(ErrorDomain::Format, "ZIP_INFLATE_FAILED", "Truncated deflate stream for: " + e.name);
      }
      if (produced > limits_.max_single_bytes || entry_written > limits_.max_single_bytes - produced) {
        return Error::make(ErrorDomain::Format, "ZIP_ENTRY_TOO_LARGE", "Entry exceeds single-file limit: " + e.name);
      }
      if (produced > limits_.max_total_bytes || cumulative_uncompressed_ > limits_.max_total_bytes - produced) {
        return Error::make(ErrorDomain::Format, "ZIP_QUOTA_EXCEEDED", "Uncompressed archive size exceeds quota");
      }
      entry_written += produced;
      cumulative_uncompressed_ += produced;
      if (limits_.verify_crc && produced > 0) {
        running_crc = crc32(running_crc, out_buf.data(), static_cast<uInt>(produced));
      }
      if (produced > 0) {
        if (auto sr = sink(out_buf.data(), produced); !sr) return sr.error();
      }
    }
  }

  if (limits_.verify_crc && static_cast<uint32_t>(running_crc) != e.crc32_val) {
    return Error::make(ErrorDomain::Format, "ZIP_CRC_MISMATCH", "CRC32 checksum mismatch for: " + e.name);
  }
  return Result<void>::success();
}

Result<std::vector<uint8_t>> ZipFileReader::readEntryBytes(const ZipEntryInfo& e) {
  std::vector<uint8_t> out;
  if (e.uncomp_size > 0 && e.uncomp_size <= limits_.max_single_bytes) {
    out.reserve(static_cast<size_t>(e.uncomp_size));
  }
  auto res = streamEntryToSink(e, [&](const uint8_t* data, size_t len) -> Result<void> {
    out.insert(out.end(), data, data + len);
    return Result<void>::success();
  });
  if (!res) return res.error();
  return out;
}

Result<void> ZipFileReader::extractEntryToFile(const ZipEntryInfo& entry,
                                               const std::filesystem::path& dest_path) {
  if (isUnixSymlinkAttr(entry.ext_attr)) {
    return Error::make(ErrorDomain::Sandbox, "ZIP_SYMLINK_FORBIDDEN",
                       "Symbolic link entry is not allowed in archive: " + entry.name);
  }
  std::error_code ec;
  if (!dest_path.parent_path().empty()) {
    std::filesystem::create_directories(toNativeLongPath(dest_path.parent_path()), ec);
    if (ec) {
      return Error::make(ErrorDomain::Io, "ZIP_MKDIR_FAILED", ec.message());
    }
  }
  std::ofstream fout(toNativeLongPath(dest_path), std::ios::binary | std::ios::trunc);
  if (!fout.is_open()) {
    return Error::make(ErrorDomain::Io, "ZIP_WRITE_FAILED", "Failed opening output file: " + entry.name);
  }

  auto res = streamEntryToSink(entry, [&](const uint8_t* data, size_t len) -> Result<void> {
    fout.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
    if (!fout) {
      return Error::make(ErrorDomain::Io, "ZIP_WRITE_FAILED", "Failed writing extracted file: " + entry.name);
    }
    return Result<void>::success();
  });
  fout.close();
  if (!res || !fout) {
    std::filesystem::remove(toNativeLongPath(dest_path), ec);
    if (!res) return res.error();
    return Error::make(ErrorDomain::Io, "ZIP_WRITE_FAILED", "Failed finalizing extracted file: " + entry.name);
  }
  return Result<void>::success();
}

Result<std::string> ZipFileReader::readEntryString(const ZipEntryInfo& entry) {
  auto bytes = readEntryBytes(entry);
  if (!bytes) return bytes.error();
  return std::string(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
}

Result<std::vector<uint8_t>> ZipFileReader::readEntryBytesByName(std::string_view normalized_name) {
  const auto* e = findEntry(normalized_name);
  if (!e) {
    return Error::make(ErrorDomain::Format, "ZIP_ENTRY_NOT_FOUND",
                       "Entry not found in archive: " + std::string(normalized_name));
  }
  return readEntryBytes(*e);
}

Result<std::unordered_map<std::string, std::string>> readZipEntries(
    const std::filesystem::path& zip_path,
    const std::vector<std::string>& wanted_paths,
    ZipLimits limits) {
  auto reader_res = ZipFileReader::open(zip_path, limits);
  if (!reader_res) return reader_res.error();
  auto& reader = reader_res.value();

  std::unordered_set<std::string> want(wanted_paths.begin(), wanted_paths.end());
  std::unordered_map<std::string, std::string> out;
  for (const auto& e : reader.entries()) {
    if (!want.contains(e.name)) continue;
    auto content = reader.readEntryString(e);
    if (!content) return content.error();
    out.emplace(e.name, std::move(content.value()));
  }
  return out;
}

Result<void> extractZipToDirectory(
    const std::filesystem::path& zip_path,
    const std::filesystem::path& target_dir,
    ZipLimits limits) {
  auto reader_res = ZipFileReader::open(zip_path, limits);
  if (!reader_res) return reader_res.error();
  auto& reader = reader_res.value();

  std::error_code ec;
  std::filesystem::create_directories(toNativeLongPath(target_dir), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "ZIP_MKDIR_FAILED", ec.message());
  }

  for (const auto& e : reader.entries()) {
    const std::filesystem::path dst = target_dir / std::filesystem::path(utf::utf8ToWide(e.name));
    if (!e.name.empty() && e.name.back() == '/') {
      std::filesystem::create_directories(toNativeLongPath(dst), ec);
      continue;
    }
    if (auto er = reader.extractEntryToFile(e, dst); !er) return er.error();
#if !defined(_WIN32)
    const uint32_t unix_mode = (e.ext_attr >> 16) & 0xFFFFu;
    const bool is_exec = ((unix_mode & 0111u) != 0) || e.name.starts_with("bin/");
    if (is_exec) {
      std::filesystem::permissions(dst,
                                   std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                                       std::filesystem::perms::others_exec,
                                   std::filesystem::perm_options::add, ec);
    }
#endif
  }
  return Result<void>::success();
}

namespace {

// 将同目录临时文件原子替换到目标路径，避免写入失败或中断毁坏原有归档
Result<void> replaceFileAtomic(const std::filesystem::path& tmp_path,
                               const std::filesystem::path& target_path) {
  const auto native_tmp = toNativeLongPath(tmp_path);
  const auto native_dst = toNativeLongPath(target_path);
#if defined(_WIN32)
  int64_t wait_ms = 20;
  DWORD last_err = 0;
  for (int attempt = 0; attempt < 8; ++attempt) {
    if (MoveFileExW(native_tmp.c_str(), native_dst.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      return Result<void>::success();
    }
    last_err = GetLastError();
    std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    wait_ms = std::min<int64_t>(wait_ms * 2, 200);
  }
  return Error::make(ErrorDomain::Io, "ZIP_COMMIT_FAILED",
                     "MoveFileExW failed finalizing archive (win32=" + std::to_string(last_err) + ")");
#else
  std::error_code ec;
  std::filesystem::rename(native_tmp, native_dst, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "ZIP_COMMIT_FAILED",
                       "Failed committing archive: " + ec.message());
  }
  return Result<void>::success();
#endif
}

}  // namespace

ZipStreamWriter::~ZipStreamWriter() {
  cleanupPartial();
}

ZipStreamWriter::ZipStreamWriter(ZipStreamWriter&& other) noexcept
    : out_path_(std::move(other.out_path_)),
      tmp_path_(std::move(other.tmp_path_)),
      fout_(std::move(other.fout_)),
      offset_(std::exchange(other.offset_, 0)),
      open_(std::exchange(other.open_, false)),
      finished_(std::exchange(other.finished_, true)),
      failed_(std::exchange(other.failed_, false)),
      entries_(std::move(other.entries_)),
      seen_names_(std::move(other.seen_names_)) {
  other.out_path_.clear();
  other.tmp_path_.clear();
}

ZipStreamWriter& ZipStreamWriter::operator=(ZipStreamWriter&& other) noexcept {
  if (this == &other) return *this;
  cleanupPartial();
  out_path_ = std::move(other.out_path_);
  tmp_path_ = std::move(other.tmp_path_);
  fout_ = std::move(other.fout_);
  offset_ = std::exchange(other.offset_, 0);
  open_ = std::exchange(other.open_, false);
  finished_ = std::exchange(other.finished_, true);
  failed_ = std::exchange(other.failed_, false);
  entries_ = std::move(other.entries_);
  seen_names_ = std::move(other.seen_names_);
  other.out_path_.clear();
  other.tmp_path_.clear();
  return *this;
}

void ZipStreamWriter::cleanupPartial() noexcept {
  if (fout_.is_open()) {
    fout_.close();
  }
  if (open_ && !finished_ && !tmp_path_.empty()) {
    std::error_code ec;
    std::filesystem::remove(toNativeLongPath(tmp_path_), ec);
  }
  open_ = false;
}

Result<ZipStreamWriter> ZipStreamWriter::open(const std::filesystem::path& out_zip_path) {
  std::error_code ec;
  if (!out_zip_path.parent_path().empty()) {
    std::filesystem::create_directories(toNativeLongPath(out_zip_path.parent_path()), ec);
    if (ec) {
      return Error::make(ErrorDomain::Io, "ZIP_MKDIR_FAILED", ec.message());
    }
  }
  // 先写入同目录临时文件，finish() 落盘关闭后再原子替换目标路径，避免异常中断毁坏既有归档
  ZipStreamWriter writer;
  writer.out_path_ = out_zip_path;
  writer.tmp_path_ = out_zip_path;
  writer.tmp_path_ += ".tmp-" + crypto::randomUuidV4().substr(0, 8);
  writer.fout_.open(toNativeLongPath(writer.tmp_path_), std::ios::binary | std::ios::trunc);
  if (!writer.fout_.is_open()) {
    writer.out_path_.clear();
    writer.tmp_path_.clear();
    return Error::make(ErrorDomain::Io, "ZIP_CREATE_FAILED",
                       "Cannot create output archive: " + utf::wideToUtf8(out_zip_path.wstring()));
  }
  writer.open_ = true;
  return writer;
}

template <typename ProduceFn>
Result<void> ZipStreamWriter::writeStreamedEntry(std::string_view zip_rel_path,
                                                 uint64_t expected_uncomp_size,
                                                 bool store_only,
                                                 uint32_t ext_attr,
                                                 ProduceFn&& produce) {
  if (!open_ || finished_ || failed_) {
    return Error::make(ErrorDomain::Io, "ZIP_WRITER_CLOSED", "ZIP writer is not open for writing");
  }
  std::string name(zip_rel_path);
  for (char& ch : name) {
    if (ch == '\\') ch = '/';
  }
  bool is_dir = false;
  if (name.size() > 0xFFFFu || !isSafeZipRelPath(name, is_dir) || is_dir) {
    return Error::make(ErrorDomain::Sandbox, "ZIP_UNSAFE_PATH", "Unsafe ZIP entry path: " + name);
  }
  if (seen_names_.contains(name)) {
    return Error::make(ErrorDomain::Format, "ZIP_DUPLICATE_ENTRY", "Duplicate ZIP entry: " + name);
  }

  constexpr uint64_t kZip64LfhReserveThreshold = 0xFF000000ULL;
  const uint16_t method = store_only ? 0u : 8u;
  // 预计体积接近 4 GiB 时预先在 Local File Header 留出 20 字节 ZIP64 扩展块，写完后原地回填精确大小与 CRC32
  const bool lfh_zip64 = expected_uncomp_size >= kZip64LfhReserveThreshold;
  const uint64_t local_off = offset_;

  std::string lh;
  lh.reserve(30u + name.size() + (lfh_zip64 ? 20u : 0u));
  writeLe32(lh, kSigLocalHeader);
  writeLe16(lh, lfh_zip64 ? 45u : 20u);
  writeLe16(lh, kZipUtf8Flag);
  writeLe16(lh, method);
  writeLe16(lh, kZipDosTimeZero);
  writeLe16(lh, kZipDosDate1980);
  writeLe32(lh, 0u);
  writeLe32(lh, lfh_zip64 ? 0xFFFFFFFFu : 0u);
  writeLe32(lh, lfh_zip64 ? 0xFFFFFFFFu : 0u);
  writeLe16(lh, static_cast<uint16_t>(name.size()));
  writeLe16(lh, lfh_zip64 ? 20u : 0u);
  lh.append(name);
  if (lfh_zip64) {
    writeLe16(lh, 0x0001u);
    writeLe16(lh, 16u);
    writeLe64(lh, 0ULL);
    writeLe64(lh, 0ULL);
  }
  auto fail = [&](ErrorDomain dom, std::string code, std::string msg) -> Error {
    failed_ = true;
    return Error::make(dom, std::move(code), std::move(msg));
  };
  auto writeBytes = [&](const void* data, size_t len, const char* what) -> Result<void> {
    fout_.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
    if (!fout_) return fail(ErrorDomain::Io, "ZIP_WRITE_FAILED", std::string(what) + name);
    offset_ += len;
    return Result<void>::success();
  };

  if (auto wr = writeBytes(lh.data(), lh.size(), "Failed writing local header: "); !wr) return wr.error();

  uLong running_crc = crc32(0L, Z_NULL, 0);
  uint64_t uncomp_size = 0;
  uint64_t comp_size = 0;

  if (method == 0u) {
    auto sink = [&](std::span<const uint8_t> chunk) -> Result<void> {
      for (size_t pos = 0; pos < chunk.size();) {
        const size_t step = std::min<size_t>(chunk.size() - pos, std::numeric_limits<uInt>::max());
        const uint8_t* p = chunk.data() + pos;
        running_crc = crc32(running_crc, p, static_cast<uInt>(step));
        if (auto wr = writeBytes(p, step, "Failed writing stored entry: "); !wr) return wr.error();
        uncomp_size += step;
        comp_size += step;
        pos += step;
      }
      return Result<void>::success();
    };
    if (auto pr = produce(sink); !pr) { failed_ = true; return pr.error(); }
  } else {
    z_stream strm{};
    if (deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
      return fail(ErrorDomain::Internal, "ZLIB_DEFLATE_INIT", "deflateInit2 failed");
    }
    struct DeflateGuard {
      z_stream* s;
      ~DeflateGuard() { deflateEnd(s); }
    } guard{&strm};

    std::vector<uint8_t> out_buf(kZipChunkBytes);
    auto sink = [&](std::span<const uint8_t> chunk) -> Result<void> {
      for (size_t pos = 0; pos < chunk.size();) {
        const size_t step = std::min<size_t>(chunk.size() - pos, std::numeric_limits<uInt>::max());
        const uint8_t* p = chunk.data() + pos;
        running_crc = crc32(running_crc, p, static_cast<uInt>(step));
        uncomp_size += step;
        strm.next_in = const_cast<Bytef*>(p);
        strm.avail_in = static_cast<uInt>(step);
        while (strm.avail_in > 0) {
          const uInt prev_in = strm.avail_in;
          strm.next_out = out_buf.data();
          strm.avail_out = static_cast<uInt>(out_buf.size());
          const int rc = deflate(&strm, Z_NO_FLUSH);
          if (rc != Z_OK && rc != Z_BUF_ERROR) {
            return fail(ErrorDomain::Internal, "ZLIB_DEFLATE_FAILED", "deflate failed for: " + name);
          }
          const size_t produced = out_buf.size() - strm.avail_out;
          if (rc == Z_BUF_ERROR && produced == 0 && strm.avail_in == prev_in) {
            return fail(ErrorDomain::Internal, "ZLIB_DEFLATE_STALLED",
                        "deflate stalled without progress for: " + name);
          }
          if (produced > 0) {
            if (auto wr = writeBytes(out_buf.data(), produced, "Failed writing compressed entry: "); !wr) {
              return wr.error();
            }
            comp_size += produced;
          }
        }
        pos += step;
      }
      return Result<void>::success();
    };
    if (auto pr = produce(sink); !pr) { failed_ = true; return pr.error(); }

    // 刷出 deflate 尾部比特并保护 Z_FINISH 在无进展时立即报错
    strm.next_in = nullptr;
    strm.avail_in = 0;
    for (;;) {
      strm.next_out = out_buf.data();
      strm.avail_out = static_cast<uInt>(out_buf.size());
      const int rc = deflate(&strm, Z_FINISH);
      if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
        return fail(ErrorDomain::Internal, "ZLIB_DEFLATE_FAILED", "deflate finish failed for: " + name);
      }
      const size_t produced = out_buf.size() - strm.avail_out;
      if (rc == Z_BUF_ERROR && produced == 0) {
        return fail(ErrorDomain::Internal, "ZLIB_DEFLATE_STALLED",
                    "deflate finish stalled without progress for: " + name);
      }
      if (produced > 0) {
        if (auto wr = writeBytes(out_buf.data(), produced, "Failed flushing compressed entry: "); !wr) {
          return wr.error();
        }
        comp_size += produced;
      }
      if (rc == Z_STREAM_END) break;
    }
  }

  if (!lfh_zip64 && (uncomp_size >= 0xFFFFFFFFULL || comp_size >= 0xFFFFFFFFULL)) {
    return fail(ErrorDomain::Format, "ZIP64_LFH_OVERFLOW",
                "Entry size exceeded 32-bit local header limit: " + name);
  }

  // 原地回填 Local File Header 中的 CRC32、压缩大小与未压缩大小，然后恢复写指针到当前末尾
  const uint32_t final_crc = static_cast<uint32_t>(running_crc);
  std::string patch;
  patch.reserve(12);
  writeLe32(patch, final_crc);
  writeLe32(patch, lfh_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(comp_size));
  writeLe32(patch, lfh_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(uncomp_size));
  fout_.seekp(static_cast<std::streamoff>(local_off + 14ULL), std::ios::beg);
  fout_.write(patch.data(), static_cast<std::streamsize>(patch.size()));
  if (lfh_zip64) {
    std::string z64_patch;
    z64_patch.reserve(16);
    writeLe64(z64_patch, uncomp_size);
    writeLe64(z64_patch, comp_size);
    fout_.seekp(static_cast<std::streamoff>(local_off + 30ULL + name.size() + 4ULL), std::ios::beg);
    fout_.write(z64_patch.data(), static_cast<std::streamsize>(z64_patch.size()));
  }
  fout_.seekp(static_cast<std::streamoff>(offset_), std::ios::beg);
  if (!fout_) return fail(ErrorDomain::Io, "ZIP_PATCH_FAILED", "Failed patching local header: " + name);

  seen_names_.insert(name);
  entries_.push_back(WrittenEntry{std::move(name), method, final_crc, comp_size, uncomp_size,
                                  ext_attr, local_off, lfh_zip64});
  return Result<void>::success();
}

Result<void> ZipStreamWriter::addBufferEntry(std::string_view zip_rel_path,
                                             std::span<const uint8_t> data,
                                             bool store_only,
                                             uint32_t ext_attr) {
  return writeStreamedEntry(
      zip_rel_path,
      data.size(),
      store_only || data.empty(),
      ext_attr,
      [&](auto&& sink) -> Result<void> {
        return data.empty() ? Result<void>::success() : sink(data);
      });
}

Result<void> ZipStreamWriter::addFileEntry(std::string_view zip_rel_path,
                                           const std::filesystem::path& host_path,
                                           bool store_only,
                                           uint32_t ext_attr) {
  const auto native_host = toNativeLongPath(host_path);
  std::error_code ec;
  const uint64_t fsize = std::filesystem::file_size(native_host, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "ZIP_OPEN_SRC_FAILED",
                       "Cannot access source file: " + utf::wideToUtf8(host_path.wstring()));
  }
  std::ifstream fin(native_host, std::ios::binary);
  if (!fin.is_open()) {
    return Error::make(ErrorDomain::Io, "ZIP_OPEN_SRC_FAILED",
                       "Cannot read source file: " + utf::wideToUtf8(host_path.wstring()));
  }

  std::vector<uint8_t> in_buf(kZipChunkBytes);
  return writeStreamedEntry(
      zip_rel_path,
      fsize,
      store_only || fsize == 0,
      ext_attr,
      [&](auto&& sink) -> Result<void> {
        for (;;) {
          fin.read(reinterpret_cast<char*>(in_buf.data()), static_cast<std::streamsize>(in_buf.size()));
          const std::streamsize got = fin.gcount();
          if (got > 0) {
            if (auto sr = sink(std::span<const uint8_t>(in_buf.data(), static_cast<size_t>(got))); !sr) {
              return sr.error();
            }
          }
          if (fin.eof()) return Result<void>::success();
          if (fin.fail()) {
            return Error::make(ErrorDomain::Io, "ZIP_READ_SRC_FAILED",
                               "Failed reading source file: " + utf::wideToUtf8(host_path.wstring()));
          }
        }
      });
}

Result<void> ZipStreamWriter::addStreamedEntry(
    std::string_view zip_rel_path,
    const std::function<Result<void>(const std::function<Result<void>(std::span<const uint8_t>)>& sink)>& producer,
    bool store_only,
    uint32_t ext_attr) {
  return writeStreamedEntry(
      zip_rel_path,
      0,
      store_only,
      ext_attr,
      [&](auto&& sink) -> Result<void> {
        if (!producer) return Result<void>::success();
        const std::function<Result<void>(std::span<const uint8_t>)> wrapped =
            [&](std::span<const uint8_t> chunk) -> Result<void> { return sink(chunk); };
        return producer(wrapped);
      });
}

Result<void> ZipStreamWriter::finish() {
  if (!open_ || finished_ || failed_) {
    return Error::make(ErrorDomain::Io, "ZIP_WRITER_CLOSED", "ZIP writer cannot be finalized");
  }

  auto failFinish = [&](Error err) -> Error {
    failed_ = true;
    cleanupPartial();
    return err;
  };
  const uint64_t cd_offset = offset_;
  uint64_t cd_size = 0;

  // 逐条写出中央目录，任意大小或偏移达到 32 位上限时按 APPNOTE 4.5.3 顺序附加 ZIP64 扩展块
  for (const auto& r : entries_) {
    const bool z64_uncomp = r.uncomp_size >= 0xFFFFFFFFULL;
    const bool z64_comp = r.comp_size >= 0xFFFFFFFFULL;
    const bool z64_off = r.local_hdr_offset >= 0xFFFFFFFFULL;
    const bool need_z64 = z64_uncomp || z64_comp || z64_off || r.lfh_zip64;

    std::string extra;
    if (z64_uncomp || z64_comp || z64_off) {
      std::string payload;
      if (z64_uncomp) writeLe64(payload, r.uncomp_size);
      if (z64_comp) writeLe64(payload, r.comp_size);
      if (z64_off) writeLe64(payload, r.local_hdr_offset);
      extra.reserve(4u + payload.size());
      writeLe16(extra, 0x0001u);
      writeLe16(extra, static_cast<uint16_t>(payload.size()));
      extra.append(payload);
    }

    const uint16_t ver = need_z64 ? 45u : 20u;
    std::string cd;
    cd.reserve(46u + r.name.size() + extra.size());
    writeLe32(cd, kSigCentralDir);
    writeLe16(cd, static_cast<uint16_t>((3u << 8) | ver));
    writeLe16(cd, ver);
    writeLe16(cd, kZipUtf8Flag);
    writeLe16(cd, r.method);
    writeLe16(cd, kZipDosTimeZero);
    writeLe16(cd, kZipDosDate1980);
    writeLe32(cd, r.crc32_val);
    writeLe32(cd, z64_comp ? 0xFFFFFFFFu : static_cast<uint32_t>(r.comp_size));
    writeLe32(cd, z64_uncomp ? 0xFFFFFFFFu : static_cast<uint32_t>(r.uncomp_size));
    writeLe16(cd, static_cast<uint16_t>(r.name.size()));
    writeLe16(cd, static_cast<uint16_t>(extra.size()));
    writeLe16(cd, 0u);
    writeLe16(cd, 0u);
    writeLe16(cd, 0u);
    writeLe32(cd, r.ext_attr);
    writeLe32(cd, z64_off ? 0xFFFFFFFFu : static_cast<uint32_t>(r.local_hdr_offset));
    cd.append(r.name);
    cd.append(extra);

    fout_.write(cd.data(), static_cast<std::streamsize>(cd.size()));
    if (!fout_) return failFinish(Error::make(ErrorDomain::Io, "ZIP_WRITE_CD_FAILED", "Failed writing ZIP central directory"));
    cd_size += cd.size();
    offset_ += cd.size();
  }

  const uint64_t entry_count = static_cast<uint64_t>(entries_.size());
  const bool need_z64_eocd =
      entry_count >= 0xFFFFULL || cd_size >= 0xFFFFFFFFULL || cd_offset >= 0xFFFFFFFFULL;

  std::string trailer;
  trailer.reserve(need_z64_eocd ? (56u + 20u + 22u) : 22u);
  if (need_z64_eocd) {
    const uint64_t z64_eocd_offset = offset_;
    // ZIP64 End of Central Directory Record (56 bytes)
    writeLe32(trailer, kSigZip64Eocd);
    writeLe64(trailer, 44ULL);
    writeLe16(trailer, (3u << 8) | 45u);
    writeLe16(trailer, 45u);
    writeLe32(trailer, 0u);
    writeLe32(trailer, 0u);
    writeLe64(trailer, entry_count);
    writeLe64(trailer, entry_count);
    writeLe64(trailer, cd_size);
    writeLe64(trailer, cd_offset);
    // ZIP64 End of Central Directory Locator (20 bytes)
    writeLe32(trailer, kSigZip64Locator);
    writeLe32(trailer, 0u);
    writeLe64(trailer, z64_eocd_offset);
    writeLe32(trailer, 1u);
  }

  writeLe32(trailer, kSigEocd);
  writeLe16(trailer, 0u);
  writeLe16(trailer, 0u);
  writeLe16(trailer, entry_count >= 0xFFFFULL ? 0xFFFFu : static_cast<uint16_t>(entry_count));
  writeLe16(trailer, entry_count >= 0xFFFFULL ? 0xFFFFu : static_cast<uint16_t>(entry_count));
  writeLe32(trailer, cd_size >= 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_size));
  writeLe32(trailer, cd_offset >= 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_offset));
  writeLe16(trailer, 0u);

  fout_.write(trailer.data(), static_cast<std::streamsize>(trailer.size()));
  offset_ += trailer.size();
  fout_.flush();
  fout_.close();
  if (!fout_) return failFinish(Error::make(ErrorDomain::Io, "ZIP_FLUSH_FAILED", "Failed finalizing output archive"));
  if (auto commit = replaceFileAtomic(tmp_path_, out_path_); !commit) return failFinish(commit.error());
  finished_ = true;
  return Result<void>::success();
}

Result<void> packDirectoryToZip(
    const std::filesystem::path& src_dir,
    const std::filesystem::path& out_zip_path) {
  std::error_code ec;
  if (!std::filesystem::is_directory(toNativeLongPath(src_dir), ec)) {
    return Error::make(ErrorDomain::Io, "ZIP_SRC_NOT_DIR", "Source path is not a directory");
  }

  const auto canon_out = std::filesystem::weakly_canonical(toNativeLongPath(out_zip_path), ec);
  ec.clear();
  std::vector<std::filesystem::path> files;
  auto it = std::filesystem::recursive_directory_iterator(toNativeLongPath(src_dir), ec);
  for (auto end = std::filesystem::recursive_directory_iterator(); !ec && it != end; it.increment(ec)) {
    std::error_code eec;
    if (it->is_directory(eec) && !eec && it->path().filename() == L".git") {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(eec) || eec) continue;
    const auto canon_f = std::filesystem::weakly_canonical(it->path(), eec);
    if (!eec && !canon_out.empty() && canon_f == canon_out) continue;
    files.push_back(it->path());
  }
  std::sort(files.begin(), files.end());

  auto writer_res = ZipStreamWriter::open(out_zip_path);
  if (!writer_res) return writer_res.error();
  auto& writer = writer_res.value();

  for (const auto& fpath : files) {
    ec.clear();
    const auto rel = std::filesystem::relative(fpath, toNativeLongPath(src_dir), ec);
    if (ec) continue;
    std::string rel_u8 = utf::wideToUtf8(rel.generic_wstring());
    if (rel_u8.empty()) continue;

    const uint32_t ext_attr = (rel_u8.starts_with("bin/") ? 0100755u : 0100644u) << 16;
    auto ar = writer.addFileEntry(rel_u8, fpath, isPrecompressedZipPath(rel_u8), ext_attr);
    if (!ar) return ar.error();
  }
  return writer.finish();
}

}  // namespace dsh::compat
