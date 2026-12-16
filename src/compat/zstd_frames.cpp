#include "compat/zstd_frames.h"

#include <zstd.h>
#include <zstd_errors.h>

#include <algorithm>
#include <cstring>
#include <fstream>

namespace dsh::compat {

namespace {

constexpr uint32_t kZstdMagic = 0xFD2FB528u;
constexpr uint32_t kSkippableMagicMask = 0xFFFFFFF0u;
constexpr uint32_t kSkippableMagicBase = 0x184D2A50u;
constexpr size_t kMaxFrameBytes = 256u * 1024u * 1024u;
constexpr size_t kScratchRetainCap = 4u * 1024u * 1024u;

struct DCtxGuard {
  ZSTD_DCtx* ctx = nullptr;
  ~DCtxGuard() {
    if (ctx) ZSTD_freeDCtx(ctx);
  }
};

uint32_t readLe32(const uint8_t* p) noexcept {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// 复用单块字节缓冲原地解压单个 Zstd 帧，避免万帧级大历史反复分配与零填充
Result<std::string_view> decompressOneFrameReuse(ZSTD_DCtx* dctx,
                                                 const uint8_t* frame_ptr,
                                                 size_t frame_len,
                                                 std::vector<char>& scratch) {
  const unsigned long long content_size = ZSTD_getFrameContentSize(frame_ptr, frame_len);
  if (content_size == ZSTD_CONTENTSIZE_ERROR) {
    return Error::make(ErrorDomain::Format, "ZSTD_CORRUPT_HEADER", "Invalid Zstd frame header");
  }

  if (content_size != ZSTD_CONTENTSIZE_UNKNOWN) {
    if (content_size > kMaxFrameBytes) {
      return Error::make(ErrorDomain::Format, "ZSTD_FRAME_TOO_LARGE", "Zstd frame exceeds 256MB safety limit");
    }
    const size_t need = static_cast<size_t>(content_size);
    if (scratch.size() < need) {
      scratch.resize(need);
    }
    const size_t rc = ZSTD_decompressDCtx(dctx, scratch.data(), need, frame_ptr, frame_len);
    if (ZSTD_isError(rc)) {
      return Error::make(ErrorDomain::Format, "ZSTD_DECOMPRESS_FAILED",
                         std::string("Zstd frame decode failed: ") + ZSTD_getErrorName(rc));
    }
    return std::string_view(scratch.data(), rc);
  }

  // 流式解压未知内容长度的帧：持续推进至 ret == 0 确保完整输出与校验和验证
  ZSTD_DCtx_reset(dctx, ZSTD_reset_session_only);
  ZSTD_inBuffer in{frame_ptr, frame_len, 0};
  const size_t step = ZSTD_DStreamOutSize();
  size_t written = 0;
  size_t ret = 1;

  while (ret != 0) {
    if (scratch.size() < written + step) {
      const size_t grown = std::min(kMaxFrameBytes, std::max(written + step, scratch.size() * 2u));
      if (grown < written + step) {
        return Error::make(ErrorDomain::Format, "ZSTD_FRAME_TOO_LARGE", "Zstd stream exceeds 256MB safety limit");
      }
      scratch.resize(grown);
    }
    ZSTD_outBuffer ob{scratch.data() + written, scratch.size() - written, 0};
    ret = ZSTD_decompressStream(dctx, &ob, &in);
    if (ZSTD_isError(ret)) {
      return Error::make(ErrorDomain::Format, "ZSTD_DECOMPRESS_FAILED",
                         std::string("Zstd stream decode failed: ") + ZSTD_getErrorName(ret));
    }
    written += ob.pos;
    if (written > kMaxFrameBytes) {
      return Error::make(ErrorDomain::Format, "ZSTD_FRAME_TOO_LARGE", "Zstd stream exceeds 256MB safety limit");
    }
    if (ret != 0 && in.pos == in.size && ob.pos == 0) {
      return Error::make(ErrorDomain::Format, "ZSTD_TRUNCATED_FRAME",
                         "Truncated Zstd stream frame before end-of-frame");
    }
  }
  return std::string_view(scratch.data(), written);
}

// 抢救末尾截断 Zstd 帧内已完整落盘的换行结尾行前缀
std::string salvageTornTailFrame(ZSTD_DCtx* dctx, const uint8_t* ptr, size_t len) {
  ZSTD_DCtx_reset(dctx, ZSTD_reset_session_only);
  ZSTD_inBuffer in_buf{ptr, len, 0};
  std::string partial;
  char chunk_buf[8192];
  for (;;) {
    ZSTD_outBuffer out_buf{chunk_buf, sizeof(chunk_buf), 0};
    const size_t ret = ZSTD_decompressStream(dctx, &out_buf, &in_buf);
    if (out_buf.pos > 0) {
      const size_t allowed = (partial.size() < kMaxFrameBytes)
                                 ? std::min(out_buf.pos, kMaxFrameBytes - partial.size())
                                 : 0u;
      if (allowed > 0) partial.append(chunk_buf, allowed);
      if (partial.size() >= kMaxFrameBytes) break;
    }
    if (ZSTD_isError(ret) || ret == 0) break;
    if (!(in_buf.pos < in_buf.size || out_buf.pos == out_buf.size)) break;
  }
  if (const size_t last_nl = partial.rfind('\n'); last_nl != std::string::npos) {
    partial.resize(last_nl + 1);
    return partial;
  }
  return {};
}

void maybeShrinkScratch(std::vector<char>& scratch, size_t last_used) {
  if (scratch.size() > kScratchRetainCap && last_used <= kScratchRetainCap / 4u) {
    std::vector<char>(65536u).swap(scratch);
  }
}

}  // namespace

Result<std::string> compressZstdFrame(std::string_view plaintext, int compression_level) {
  ZSTD_CCtx* cctx = ZSTD_createCCtx();
  if (!cctx) {
    return Error::make(ErrorDomain::Internal, "ZSTD_ALLOC", "Failed to create ZSTD_CCtx");
  }

  // 精确对齐 dsh：强制开启 4 字节内容校验和，用于崩溃尾帧与静默坏块检测
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, compression_level);
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 1);

  const size_t bound = ZSTD_compressBound(plaintext.size());
  std::string out(bound, '\0');
  const size_t written = ZSTD_compress2(cctx, out.data(), out.size(), plaintext.data(), plaintext.size());
  ZSTD_freeCCtx(cctx);

  if (ZSTD_isError(written)) {
    return Error::make(ErrorDomain::Internal, "ZSTD_COMPRESS_FAILED",
                       std::string("Zstd compress failed: ") + ZSTD_getErrorName(written));
  }
  out.resize(written);
  return out;
}

Result<std::string> decompressFirstZstdFrame(std::span<const uint8_t> data) {
  if (data.size() < 4) {
    return Error::make(ErrorDomain::Format, "ZSTD_EMPTY", "Empty or truncated Zstd session log");
  }
  const uint32_t magic = readLe32(data.data());
  if (magic != kZstdMagic) {
    return Error::make(ErrorDomain::Format, "ZSTD_BAD_MAGIC", "First frame does not start with Zstd magic");
  }
  const size_t frame_len = ZSTD_findFrameCompressedSize(data.data(), data.size());
  if (ZSTD_isError(frame_len)) {
    return Error::make(ErrorDomain::Format, "ZSTD_TORN_HEADER_FRAME",
                       std::string("Corrupt or incomplete Zstd header frame: ") + ZSTD_getErrorName(frame_len));
  }

  // 复用线程局部 ZSTD_DCtx，避免启动扫描数百个会话首帧时反复 malloc/free 128KB 解压上下文
  thread_local DCtxGuard tl_dctx{ZSTD_createDCtx()};
  ZSTD_DCtx* dctx = tl_dctx.ctx;
  if (!dctx) {
    return Error::make(ErrorDomain::Internal, "ZSTD_ALLOC", "Failed to create ZSTD_DCtx");
  }
  std::vector<char> scratch;
  auto decoded = decompressOneFrameReuse(dctx, data.data(), frame_len, scratch);
  std::string out;
  if (decoded) {
    out.assign(decoded.value().data(), decoded.value().size());
  }
  if (!decoded) return decoded.error();
  return out;
}

Result<ZstdStreamSummary> forEachZstdFrameWithSpan(
    std::span<const uint8_t> data,
    const std::function<bool(size_t frame_index, const ZstdFrameSpan& span, std::string_view frame_text)>& on_frame) {
  if (data.empty()) {
    return Error::make(ErrorDomain::Format, "ZSTD_EMPTY", "Empty Zstd session log");
  }

  ZSTD_DCtx* dctx = ZSTD_createDCtx();
  if (!dctx) {
    return Error::make(ErrorDomain::Internal, "ZSTD_ALLOC", "Failed to create ZSTD_DCtx");
  }
  DCtxGuard dctx_guard{dctx};

  ZstdStreamSummary summary;
  std::vector<char> scratch(65536u);
  size_t offset = 0;

  while (offset < data.size()) {
    const size_t rem = data.size() - offset;
    if (rem < 4) {
      if (summary.frame_count == 0) {
        return Error::make(ErrorDomain::Format, "ZSTD_TORN_HEADER_FRAME", "Truncated first Zstd frame");
      }
      summary.has_torn_tail = true;
      break;
    }

    const uint32_t magic = readLe32(data.data() + offset);
    if ((magic & kSkippableMagicMask) == kSkippableMagicBase) {
      if (rem < 8) {
        summary.has_torn_tail = true;
        break;
      }
      const uint32_t skip_len = readLe32(data.data() + offset + 4);
      const size_t total_skip = 8u + static_cast<size_t>(skip_len);
      if (total_skip > rem) {
        summary.has_torn_tail = true;
        break;
      }
      offset += total_skip;
      summary.committed_bytes = offset;
      continue;
    }

    if (magic != kZstdMagic) {
      if (summary.frame_count == 0) {
        return Error::make(ErrorDomain::Format, "ZSTD_BAD_MAGIC", "Invalid Zstd magic at start of log");
      }
      summary.has_torn_tail = true;
      break;
    }

    const size_t frame_len = ZSTD_findFrameCompressedSize(data.data() + offset, rem);
    if (ZSTD_isError(frame_len) || frame_len > rem) {
      if (summary.frame_count == 0) {
        return Error::make(ErrorDomain::Format, "ZSTD_TORN_HEADER_FRAME", "Incomplete first Zstd frame");
      }
      std::string partial = salvageTornTailFrame(dctx, data.data() + offset, rem);
      if (!partial.empty()) {
        summary.salvaged_tail_frame = true;
        const size_t idx = summary.frame_count++;
        const ZstdFrameSpan span{offset, static_cast<uint32_t>(rem), true};
        if (on_frame && !on_frame(idx, span, partial)) {
          summary.stopped_early = true;
        }
      }
      summary.has_torn_tail = true;
      break;
    }

    auto decoded = decompressOneFrameReuse(dctx, data.data() + offset, frame_len, scratch);
    if (!decoded) {
      if (summary.frame_count == 0 || (offset + frame_len) < data.size()) {
        return decoded.error();
      }
      summary.has_torn_tail = true;
      break;
    }

    const size_t idx = summary.frame_count++;
    const ZstdFrameSpan span{offset, static_cast<uint32_t>(frame_len), false};
    offset += frame_len;
    summary.committed_bytes = offset;
    const size_t used_len = decoded.value().size();
    const bool keep_going = !on_frame || on_frame(idx, span, decoded.value());
    maybeShrinkScratch(scratch, used_len);
    if (!keep_going) {
      summary.stopped_early = true;
      break;
    }
  }

  return summary;
}

Result<ZstdStreamSummary> forEachZstdFileFrameWithSpan(
    const std::filesystem::path& native_path,
    const std::function<bool(size_t frame_index, const ZstdFrameSpan& span, std::string_view frame_text)>& on_frame,
    uint64_t max_bytes) {
  std::ifstream in(native_path, std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Failed to open session log");
  }
  in.seekg(0, std::ios::end);
  const auto end_pos = in.tellg();
  if (end_pos < 0) {
    return Error::make(ErrorDomain::Io, "READ_FAILED", "Failed to query session log size");
  }
  const uint64_t limit = std::min<uint64_t>(static_cast<uint64_t>(end_pos), max_bytes);
  if (limit == 0) {
    return Error::make(ErrorDomain::Format, "ZSTD_EMPTY", "Empty Zstd session log");
  }
  in.seekg(0, std::ios::beg);

  ZSTD_DCtx* dctx = ZSTD_createDCtx();
  if (!dctx) {
    return Error::make(ErrorDomain::Internal, "ZSTD_ALLOC", "Failed to create ZSTD_DCtx");
  }
  DCtxGuard dctx_guard{dctx};

  constexpr size_t kChunkBytes = 256u * 1024u;
  constexpr size_t kBufRetainCap = 1024u * 1024u;
  ZstdStreamSummary summary;
  std::vector<uint8_t> buf;
  buf.reserve(kChunkBytes);
  std::vector<char> scratch(65536u);
  uint64_t file_pos = 0;
  uint64_t base_offset = 0;
  size_t buf_start = 0;
  size_t buf_end = 0;

  auto avail = [&]() noexcept -> size_t { return buf_end - buf_start; };
  auto curOffset = [&]() noexcept -> uint64_t { return base_offset + buf_start; };
  auto ensureBytes = [&](size_t need) -> bool {
    if (avail() >= need) return true;
    if (file_pos >= limit) return false;
    // 压缩未读区间回头部，避免缓冲无限向后偏移增长
    if (buf_start > 0) {
      const size_t rem_avail = avail();
      if (rem_avail > 0) {
        std::memmove(buf.data(), buf.data() + buf_start, rem_avail);
      }
      base_offset += buf_start;
      buf_start = 0;
      buf_end = rem_avail;
    }
    const size_t missing = need - buf_end;
    const size_t want = static_cast<size_t>(
        std::min<uint64_t>(limit - file_pos, std::max<size_t>(missing, kChunkBytes)));
    if (want == 0) return false;
    if (buf.size() < buf_end + want) {
      buf.resize(buf_end + want);
    }
    in.read(reinterpret_cast<char*>(buf.data() + buf_end), static_cast<std::streamsize>(want));
    const auto got = in.gcount();
    if (got <= 0) return false;
    buf_end += static_cast<size_t>(got);
    file_pos += static_cast<uint64_t>(got);
    return avail() >= need;
  };
  auto maybeShrinkBuf = [&]() {
    if (buf.capacity() > kBufRetainCap && avail() <= kChunkBytes) {
      std::vector<uint8_t> compact;
      compact.reserve(kChunkBytes);
      compact.assign(buf.begin() + static_cast<std::ptrdiff_t>(buf_start),
                     buf.begin() + static_cast<std::ptrdiff_t>(buf_end));
      base_offset += buf_start;
      buf_start = 0;
      buf_end = compact.size();
      buf.swap(compact);
    }
  };

  while (curOffset() < limit) {
    if (!ensureBytes(4)) {
      if (summary.frame_count == 0) {
        return Error::make(ErrorDomain::Format, "ZSTD_TORN_HEADER_FRAME", "Truncated first Zstd frame");
      }
      summary.has_torn_tail = true;
      break;
    }

    const uint64_t frame_offset = curOffset();
    const uint32_t magic = readLe32(buf.data() + buf_start);
    if ((magic & kSkippableMagicMask) == kSkippableMagicBase) {
      if (!ensureBytes(8)) {
        summary.has_torn_tail = true;
        break;
      }
      const uint32_t skip_len = readLe32(buf.data() + buf_start + 4);
      const uint64_t total_skip = 8u + static_cast<uint64_t>(skip_len);
      if (frame_offset + total_skip > limit) {
        summary.has_torn_tail = true;
        break;
      }
      if (total_skip <= avail()) {
        buf_start += static_cast<size_t>(total_skip);
      } else {
        const uint64_t next_pos = frame_offset + total_skip;
        in.clear();
        in.seekg(static_cast<std::streamoff>(next_pos), std::ios::beg);
        if (!in) {
          return Error::make(ErrorDomain::Io, "READ_FAILED", "Failed to seek past skippable Zstd frame");
        }
        file_pos = next_pos;
        base_offset = next_pos;
        buf_start = 0;
        buf_end = 0;
      }
      summary.committed_bytes = static_cast<size_t>(curOffset());
      continue;
    }

    if (magic != kZstdMagic) {
      if (summary.frame_count == 0) {
        return Error::make(ErrorDomain::Format, "ZSTD_BAD_MAGIC", "Invalid Zstd magic at start of log");
      }
      summary.has_torn_tail = true;
      break;
    }

    // 帧长度可能超过单次 256 KiB 缓冲，仅当 Zstd 明确报告源长度不足时继续按块读取直至帧尾，损坏块头立即终止
    size_t frame_len = ZSTD_findFrameCompressedSize(buf.data() + buf_start, avail());
    while (ZSTD_isError(frame_len) && ZSTD_getErrorCode(frame_len) == ZSTD_error_srcSize_wrong &&
           file_pos < limit && avail() < kMaxFrameBytes) {
      const size_t step = std::min<size_t>(std::max<size_t>(kChunkBytes, avail()), 4u * 1024u * 1024u);
      const size_t prev_avail = avail();
      (void)ensureBytes(prev_avail + step);
      if (avail() == prev_avail) break;
      frame_len = ZSTD_findFrameCompressedSize(buf.data() + buf_start, avail());
    }

    if (ZSTD_isError(frame_len) || frame_len > avail()) {
      if (summary.frame_count == 0) {
        return Error::make(ErrorDomain::Format, "ZSTD_TORN_HEADER_FRAME", "Incomplete first Zstd frame");
      }
      std::string partial = salvageTornTailFrame(dctx, buf.data() + buf_start, avail());
      if (!partial.empty()) {
        summary.salvaged_tail_frame = true;
        const size_t idx = summary.frame_count++;
        const ZstdFrameSpan span{frame_offset, static_cast<uint32_t>(std::min<size_t>(avail(), UINT32_MAX)), true};
        if (on_frame && !on_frame(idx, span, partial)) {
          summary.stopped_early = true;
        }
      }
      summary.has_torn_tail = true;
      break;
    }

    auto decoded = decompressOneFrameReuse(dctx, buf.data() + buf_start, frame_len, scratch);
    if (!decoded) {
      if (summary.frame_count == 0 || (frame_offset + frame_len) < limit) {
        return decoded.error();
      }
      summary.has_torn_tail = true;
      break;
    }

    const size_t idx = summary.frame_count++;
    const ZstdFrameSpan span{frame_offset, static_cast<uint32_t>(frame_len), false};
    buf_start += frame_len;
    summary.committed_bytes = static_cast<size_t>(curOffset());
    const size_t used_len = decoded.value().size();
    const bool keep_going = !on_frame || on_frame(idx, span, decoded.value());
    maybeShrinkScratch(scratch, used_len);
    maybeShrinkBuf();
    if (!keep_going) {
      summary.stopped_early = true;
      break;
    }
  }

  return summary;
}

Result<ZstdStreamSummary> forEachZstdFrame(
    std::span<const uint8_t> data,
    const std::function<bool(size_t frame_index, std::string_view frame_text, bool is_salvaged_tail)>& on_frame) {
  return forEachZstdFrameWithSpan(
      data, [&](size_t idx, const ZstdFrameSpan& span, std::string_view text) {
        return !on_frame || on_frame(idx, text, span.is_salvaged_tail);
      });
}

Result<void> decompressZstdFileFrameRange(
    const std::filesystem::path& native_path,
    std::span<const ZstdFrameSpan> frame_spans,
    const std::function<bool(size_t local_index, std::string_view frame_text)>& on_frame) {
  if (frame_spans.empty()) return {};

  const uint64_t start_off = frame_spans.front().file_offset;
  const uint64_t end_off = frame_spans.back().file_offset + frame_spans.back().compressed_size;
  if (end_off < start_off) {
    return Error::make(ErrorDomain::Format, "ZSTD_INVALID_RANGE", "Invalid Zstd frame range");
  }
  const size_t read_len = static_cast<size_t>(end_off - start_off);

  std::ifstream in(native_path, std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Failed to open session log for range read");
  }
  std::vector<uint8_t> raw(read_len);
  if (read_len > 0) {
    in.seekg(static_cast<std::streamoff>(start_off), std::ios::beg);
    in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(read_len));
    if (!in) {
      return Error::make(ErrorDomain::Io, "READ_FAILED", "Failed to read Zstd frame range");
    }
  }
  in.close();

  ZSTD_DCtx* dctx = ZSTD_createDCtx();
  if (!dctx) {
    return Error::make(ErrorDomain::Internal, "ZSTD_ALLOC", "Failed to create ZSTD_DCtx");
  }
  DCtxGuard dctx_guard{dctx};
  std::vector<char> scratch(65536u);

  for (size_t i = 0; i < frame_spans.size(); ++i) {
    const auto& sp = frame_spans[i];
    if (sp.file_offset < start_off || (sp.file_offset - start_off) + sp.compressed_size > raw.size()) {
      return Error::make(ErrorDomain::Format, "ZSTD_RANGE_OOB", "Frame span out of loaded range");
    }
    const uint8_t* ptr = raw.data() + static_cast<size_t>(sp.file_offset - start_off);
    if (sp.is_salvaged_tail) {
      std::string partial = salvageTornTailFrame(dctx, ptr, sp.compressed_size);
      if (!partial.empty() && on_frame && !on_frame(i, partial)) break;
      continue;
    }
    auto decoded = decompressOneFrameReuse(dctx, ptr, sp.compressed_size, scratch);
    if (!decoded) {
      return decoded.error();
    }
    const size_t used_len = decoded.value().size();
    const bool keep_going = !on_frame || on_frame(i, decoded.value());
    maybeShrinkScratch(scratch, used_len);
    if (!keep_going) break;
  }

  return {};
}

Result<DecodedZstdFrames> decompressAllZstdFrames(std::span<const uint8_t> data) {
  DecodedZstdFrames result;
  auto summary = forEachZstdFrame(data, [&](size_t, std::string_view frame_text, bool) {
    result.frames.emplace_back(frame_text);
    return true;
  });
  if (!summary) return summary.error();
  result.committed_bytes = summary.value().committed_bytes;
  result.has_torn_tail = summary.value().has_torn_tail;
  return result;
}

}  // namespace dsh::compat
