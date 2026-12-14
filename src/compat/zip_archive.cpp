#include "compat/zip_archive.h"

#include "base/utf.h"
#include "compat/paths.h"

#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <span>
#include <unordered_set>

namespace dsh::compat {

namespace {

constexpr uint16_t kZipUtf8Flag = 0x0800u;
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

Result<std::string> deflateRaw(std::string_view plain) {
  z_stream strm{};
  if (deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return Error::make(ErrorDomain::Internal, "ZLIB_DEFLATE_INIT", "deflateInit2 failed");
  }
  std::string out(deflateBound(&strm, static_cast<uLong>(plain.size())), '\0');
  strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(plain.data()));
  strm.avail_in = static_cast<uInt>(plain.size());
  strm.next_out = reinterpret_cast<Bytef*>(out.data());
  strm.avail_out = static_cast<uInt>(out.size());
  const int rc = deflate(&strm, Z_FINISH);
  const size_t written = static_cast<size_t>(strm.total_out);
  deflateEnd(&strm);
  if (rc != Z_STREAM_END) {
    return Error::make(ErrorDomain::Internal, "ZLIB_DEFLATE_FAILED", "deflate failed");
  }
  out.resize(written);
  return out;
}

}  // namespace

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

  constexpr size_t kChunk = 64u * 1024u;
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
    uint8_t buf[kChunk];
    uint64_t remaining = e.uncomp_size;
    while (remaining > 0) {
      const size_t step = static_cast<size_t>(std::min<uint64_t>(remaining, kChunk));
      file_.read(reinterpret_cast<char*>(buf), static_cast<std::streamsize>(step));
      if (static_cast<size_t>(file_.gcount()) != step) {
        return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed reading stored entry: " + e.name);
      }
      entry_written += step;
      cumulative_uncompressed_ += step;
      if (limits_.verify_crc) {
        running_crc = crc32(running_crc, buf, static_cast<uInt>(step));
      }
      if (auto sr = sink(buf, step); !sr) return sr.error();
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

    // 单次 seek 定位后按 64 KiB 分块流式解压并同步在 L1 缓存累加 CRC32
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(data_off), std::ios::beg);
    if (!file_) {
      return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed seeking compressed entry: " + e.name);
    }

    uint8_t in_buf[kChunk];
    uint8_t out_buf[kChunk];
    uint64_t remaining_in = e.comp_size;
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
      if (strm.avail_in == 0 && remaining_in > 0) {
        const size_t to_read = static_cast<size_t>(std::min<uint64_t>(remaining_in, kChunk));
        file_.read(reinterpret_cast<char*>(in_buf), static_cast<std::streamsize>(to_read));
        if (static_cast<size_t>(file_.gcount()) != to_read) {
          return Error::make(ErrorDomain::Io, "ZIP_READ_FAILED", "Failed reading compressed entry: " + e.name);
        }
        remaining_in -= to_read;
        strm.next_in = in_buf;
        strm.avail_in = static_cast<uInt>(to_read);
      }
      strm.next_out = out_buf;
      strm.avail_out = static_cast<uInt>(kChunk);
      rc = inflate(&strm, Z_NO_FLUSH);
      if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
        return Error::make(ErrorDomain::Format, "ZIP_INFLATE_FAILED", "Deflate decode failed for: " + e.name);
      }
      const size_t produced = kChunk - strm.avail_out;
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
        running_crc = crc32(running_crc, out_buf, static_cast<uInt>(produced));
      }
      if (produced > 0) {
        if (auto sr = sink(out_buf, produced); !sr) return sr.error();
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

Result<void> packDirectoryToZip(
    const std::filesystem::path& src_dir,
    const std::filesystem::path& out_zip_path) {
  std::error_code ec;
  if (!std::filesystem::is_directory(toNativeLongPath(src_dir), ec)) {
    return Error::make(ErrorDomain::Io, "ZIP_SRC_NOT_DIR", "Source path is not a directory");
  }

  struct PackedRec {
    std::string rel_name;
    uint16_t method = 8;
    uint32_t crc = 0;
    uint32_t comp_sz = 0;
    uint32_t uncomp_sz = 0;
    uint32_t ext_attr = 0;
    uint32_t local_off = 0;
  };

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

  std::filesystem::create_directories(toNativeLongPath(out_zip_path.parent_path()), ec);
  std::ofstream fout(toNativeLongPath(out_zip_path), std::ios::binary | std::ios::trunc);
  if (!fout.is_open()) {
    return Error::make(ErrorDomain::Io, "ZIP_CREATE_FAILED", "Cannot create output archive");
  }

  std::vector<PackedRec> recs;
  recs.reserve(files.size());
  uint64_t offset = 0;

  for (const auto& fpath : files) {
    ec.clear();
    const auto rel = std::filesystem::relative(fpath, toNativeLongPath(src_dir), ec);
    if (ec) continue;
    std::string rel_u8 = utf::wideToUtf8(rel.generic_wstring());
    if (rel_u8.empty()) continue;

    std::ifstream fin(fpath, std::ios::binary | std::ios::ate);
    if (!fin.is_open()) {
      return Error::make(ErrorDomain::Io, "ZIP_READ_SRC_FAILED", "Cannot read source file: " + rel_u8);
    }
    const auto fsize = fin.tellg();
    fin.seekg(0, std::ios::beg);
    std::string plain;
    if (fsize > 0) {
      plain.resize(static_cast<size_t>(fsize));
      if (!fin.read(plain.data(), fsize)) {
        return Error::make(ErrorDomain::Io, "ZIP_READ_SRC_FAILED", "Failed reading source file: " + rel_u8);
      }
    }
    const uint32_t crc =
        static_cast<uint32_t>(crc32(0L, reinterpret_cast<const Bytef*>(plain.data()), static_cast<uInt>(plain.size())));

    auto comp_res = deflateRaw(plain);
    if (!comp_res) return comp_res.error();
    const bool use_deflate = comp_res.value().size() < plain.size();
    const std::string& payload = use_deflate ? comp_res.value() : plain;

    PackedRec r;
    r.rel_name = std::move(rel_u8);
    r.method = use_deflate ? 8u : 0u;
    r.crc = crc;
    r.comp_sz = static_cast<uint32_t>(payload.size());
    r.uncomp_sz = static_cast<uint32_t>(plain.size());
    r.ext_attr = (r.rel_name.starts_with("bin/") ? 0100755u : 0100644u) << 16;
    r.local_off = static_cast<uint32_t>(offset);

    std::string lh;
    lh.reserve(30 + r.rel_name.size());
    writeLe32(lh, kSigLocalHeader);
    writeLe16(lh, 20u);
    writeLe16(lh, kZipUtf8Flag);
    writeLe16(lh, r.method);
    writeLe16(lh, 0u);
    writeLe16(lh, 0u);
    writeLe32(lh, r.crc);
    writeLe32(lh, r.comp_sz);
    writeLe32(lh, r.uncomp_sz);
    writeLe16(lh, static_cast<uint16_t>(r.rel_name.size()));
    writeLe16(lh, 0u);
    lh.append(r.rel_name);

    fout.write(lh.data(), static_cast<std::streamsize>(lh.size()));
    if (!payload.empty()) {
      fout.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    offset += lh.size() + payload.size();
    recs.push_back(std::move(r));
  }

  const uint32_t cd_offset = static_cast<uint32_t>(offset);
  std::string cd;
  for (const auto& r : recs) {
    writeLe32(cd, kSigCentralDir);
    writeLe16(cd, (3u << 8) | 20u);
    writeLe16(cd, 20u);
    writeLe16(cd, kZipUtf8Flag);
    writeLe16(cd, r.method);
    writeLe16(cd, 0u);
    writeLe16(cd, 0u);
    writeLe32(cd, r.crc);
    writeLe32(cd, r.comp_sz);
    writeLe32(cd, r.uncomp_sz);
    writeLe16(cd, static_cast<uint16_t>(r.rel_name.size()));
    writeLe16(cd, 0u);
    writeLe16(cd, 0u);
    writeLe16(cd, 0u);
    writeLe16(cd, 0u);
    writeLe32(cd, r.ext_attr);
    writeLe32(cd, r.local_off);
    cd.append(r.rel_name);
  }
  fout.write(cd.data(), static_cast<std::streamsize>(cd.size()));

  std::string eocd;
  eocd.reserve(22);
  writeLe32(eocd, kSigEocd);
  writeLe16(eocd, 0u);
  writeLe16(eocd, 0u);
  writeLe16(eocd, static_cast<uint16_t>(recs.size()));
  writeLe16(eocd, static_cast<uint16_t>(recs.size()));
  writeLe32(eocd, static_cast<uint32_t>(cd.size()));
  writeLe32(eocd, cd_offset);
  writeLe16(eocd, 0u);
  fout.write(eocd.data(), static_cast<std::streamsize>(eocd.size()));
  fout.close();
  if (!fout) {
    return Error::make(ErrorDomain::Io, "ZIP_FLUSH_FAILED", "Failed finalizing output archive");
  }
  return Result<void>::success();
}

}  // namespace dsh::compat
