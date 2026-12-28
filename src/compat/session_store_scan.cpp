#include "compat/session_store.h"
#include "compat/session_store_internal.h"

#include <algorithm>
#include <chrono>
#include <fstream>

namespace dsh::compat {

using namespace session_store_detail;

Result<ScanSessionMeta> SessionStore::scanSession(
    const std::filesystem::path& log_path,
    const std::function<bool(SessionEvent&&)>& on_event) const {
  const auto native_path = toNativeLongPath(log_path);
  const std::string fname = utf::wideToUtf8(log_path.filename().wstring());
  LogCompression comp = LogCompression::Zstd;
  auto phys_ver = parseGenerationLogFilename(fname, comp);
  if (!phys_ver.has_value()) {
    return Error::make(ErrorDomain::Format, "INVALID_LOG_FILENAME", "Non-canonical session log: " + fname);
  }

  // 有界 256 KiB 分块流式扫描纯文本 .jsonl 行，避免整文件 readAllBytes 峰值并精确识别末尾残缺行
  struct PlainStreamSummary {
    bool had_torn_tail = false;
    size_t committed_bytes = 0;
  };
  auto forEachPlainJsonlLine = [](const std::filesystem::path& path,
                                  uint64_t max_bytes,
                                  const std::function<bool(std::string_view line, uint64_t line_start, uint64_t next_offset)>& on_line)
      -> Result<PlainStreamSummary> {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Failed to open session log");
    }
    in.seekg(0, std::ios::end);
    const auto end_pos = in.tellg();
    if (end_pos < 0) {
      return Error::make(ErrorDomain::Io, "READ_FAILED", "Failed to query session log size");
    }
    const uint64_t limit = std::min<uint64_t>(static_cast<uint64_t>(end_pos), max_bytes);
    in.seekg(0, std::ios::beg);

    constexpr size_t kChunkBytes = 256u * 1024u;
    std::string buf;
    buf.reserve(kChunkBytes);
    std::string chunk(kChunkBytes, '\0');
    uint64_t file_pos = 0;
    uint64_t line_start = 0;
    PlainStreamSummary sum;

    while (file_pos < limit) {
      const size_t want = static_cast<size_t>(std::min<uint64_t>(limit - file_pos, kChunkBytes));
      in.read(chunk.data(), static_cast<std::streamsize>(want));
      const auto got = in.gcount();
      if (got <= 0) break;
      const size_t scan_from = buf.size();
      buf.append(chunk.data(), static_cast<size_t>(got));
      file_pos += static_cast<uint64_t>(got);

      size_t pos = 0;
      size_t search_pos = scan_from;
      bool stop = false;
      while (pos < buf.size()) {
        const size_t nl = buf.find('\n', search_pos);
        if (nl == std::string::npos) break;
        const uint64_t cur_start = line_start;
        const uint64_t next_off = line_start + static_cast<uint64_t>(nl - pos + 1);
        sum.committed_bytes = static_cast<size_t>(next_off);
        if (nl > pos) {
          if (on_line && !on_line(std::string_view(buf).substr(pos, nl - pos), cur_start, next_off)) {
            stop = true;
            break;
          }
        }
        line_start = next_off;
        pos = nl + 1;
        search_pos = pos;
      }
      if (stop) return sum;
      if (pos > 0) {
        buf.erase(0, pos);
        if (buf.capacity() > 1024u * 1024u && buf.size() <= kChunkBytes) {
          std::string fresh;
          fresh.reserve(kChunkBytes);
          fresh.assign(buf);
          buf.swap(fresh);
        }
      }
    }
    if (!buf.empty()) {
      sum.had_torn_tail = true;
      sum.committed_bytes = static_cast<size_t>(line_start);
    }
    return sum;
  };

  ScanSessionMeta meta;
  bool header_parsed = false;
  std::optional<Error> fatal_err;

  bool caller_stopped = false;
  auto consumeEventLine = [&](std::string_view line, bool ignore_error = false) -> bool {
    auto ev = parseEventLine(line, meta.source_version);
    if (!ev) {
      if (!ignore_error) fatal_err = ev.error();
      return false;
    }
    const SessionSeq expected_seq = meta.event_count;
    if (meta.source_version == kSessionFormatVersion && ev.value().seq != expected_seq) {
      if (!ignore_error) {
        fatal_err = Error::make(ErrorDomain::Format, "NON_CONTIGUOUS_SEQ",
                                "Session log seq gap at index " + std::to_string(expected_seq));
      }
      return false;
    }
    ev.value().seq = expected_seq;
    if (ev.value().type == "session/end-seed" && ev.value().data.is_object() &&
        ev.value().data.value("inherited", false)) {
      meta.inherited_event_count = expected_seq;
    }
    if (on_event && !on_event(std::move(ev.value()))) {
      caller_stopped = true;
      return false;  // 未消费的事件不计入 event_count
    }
    ++meta.event_count;
    return true;
  };

  if (comp == LogCompression::Zstd) {
    uint64_t count_before_last_frame = 0;
    auto zsum = forEachZstdFileFrameWithSpan(
        native_path,
        [&](size_t frame_idx, const ZstdFrameSpan& span, std::string_view text) -> bool {
      if (frame_idx == 0) {
        const size_t first_nl = text.find('\n');
        if (text.empty() || first_nl == std::string_view::npos || first_nl != text.size() - 1) {
          fatal_err = Error::make(ErrorDomain::Format, "CORRUPT_HEADER_FRAME",
                                  "First Zstd frame must contain exactly one header line");
          return false;
        }
        auto hdr = parseHeaderLine(text.substr(0, first_nl));
        if (!hdr) {
          fatal_err = hdr.error();
          return false;
        }
        meta.source_version = hdr.value().version;
        meta.header = std::move(hdr.value());
        meta.header.version = kSessionFormatVersion;
        header_parsed = true;
        return true;
      }

      count_before_last_frame = meta.event_count;
      size_t start = 0;
      while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        if (end > start) {
          if (!consumeEventLine(text.substr(start, end - start), span.is_salvaged_tail)) {
            return span.is_salvaged_tail && !caller_stopped;
          }
        }
        start = end + 1;
      }
      return true;
    });
    if (!zsum) {
      return zsum.error();
    }
    meta.had_torn_tail = zsum.value().has_torn_tail;
    meta.committed_bytes = zsum.value().committed_bytes;
    meta.committed_event_count = zsum.value().salvaged_tail_frame ? count_before_last_frame : meta.event_count;
  } else {
    size_t line_idx = 0;
    auto psum = forEachPlainJsonlLine(
        native_path, UINT64_MAX, [&](std::string_view ln, uint64_t, uint64_t) -> bool {
          if (line_idx == 0) {
            auto hdr = parseHeaderLine(ln);
            if (!hdr) {
              fatal_err = hdr.error();
              return false;
            }
            meta.source_version = hdr.value().version;
            meta.header = std::move(hdr.value());
            meta.header.version = kSessionFormatVersion;
            header_parsed = true;
          } else {
            if (!consumeEventLine(ln)) return false;
          }
          ++line_idx;
          return true;
        });
    if (!psum) return psum.error();
    meta.had_torn_tail = psum.value().had_torn_tail;
    meta.committed_bytes = psum.value().committed_bytes;
    meta.committed_event_count = meta.event_count;
  }

  if (fatal_err.has_value()) {
    return *fatal_err;
  }
  if (!header_parsed) {
    return Error::make(ErrorDomain::Format, "EMPTY_LOG", "Session log has no header");
  }
  return meta;
}

Result<std::shared_ptr<SessionLogIndex>> SessionStore::scanSessionIndexed(
    const std::filesystem::path& log_path,
    const std::function<bool(const SessionEventEnvelope& env,
                             std::string_view raw_line,
                             uint32_t frame_index,
                             int source_version)>& on_line,
    uint64_t max_bytes) const {
  const auto native_path = toNativeLongPath(log_path);
  const auto clean_path = stripNativeLongPathPrefix(log_path);
  const std::string fname = utf::wideToUtf8(log_path.filename().wstring());
  LogCompression comp = LogCompression::Zstd;
  auto phys_ver = parseGenerationLogFilename(fname, comp);
  if (!phys_ver.has_value()) {
    return Error::make(ErrorDomain::Format, "INVALID_LOG_FILENAME", "Non-canonical session log: " + fname);
  }

  std::error_code ec;
  const uint64_t fsize = std::filesystem::file_size(native_path, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Failed to stat session log");
  }
  const auto mtime = std::filesystem::last_write_time(native_path, ec);
  const int64_t mtime_ns = ec ? 0 : mtime.time_since_epoch().count();
  const uint64_t effective_bytes = std::min(fsize, max_bytes);

  auto index = std::make_shared<SessionLogIndex>();
  index->log_path = clean_path;
  index->file_size = effective_bytes;
  index->mtime_ns = mtime_ns;
  index->is_zstd = (comp == LogCompression::Zstd);
  index->committed_bytes = static_cast<size_t>(effective_bytes);

  bool header_parsed = false;
  std::optional<Error> fatal_err;
  bool caller_stopped = false;
  int cur_turn = 0;
  uint32_t pending_pre_turn_frame = UINT32_MAX;
  uint64_t pending_pre_turn_seq = UINT64_MAX;
  bool in_turn = false;

  auto consumeEnvelopeLine = [&](std::string_view line, uint32_t frame_idx, bool ignore_error) -> bool {
    SessionEventEnvelope env;
    // 托管降级解析产出的 type 字符串生命周期，避免 env.type 成为悬空 string_view
    std::string fallback_type_storage;
    if (!scanEventEnvelope(line, env)) {
      if (!ignore_error) {
        // 回退至完整 parseEventLine 以便兼容孤立代理对转义行或产出标准错误码
        auto parsed = parseEventLine(line, index->source_version);
        if (!parsed) {
          fatal_err = parsed.error();
          return false;
        }
        fallback_type_storage = std::move(parsed.value().type);
        env.type = fallback_type_storage;
        env.seq = parsed.value().seq;
        env.has_seq = true;
        env.time_ms = parsed.value().time_ms;
        env.ignorable = parsed.value().ignorable;
        env.needs_full_parse = true;
      } else {
        return false;
      }
    }

    const SessionSeq expected_seq = index->event_count;
    if (index->source_version == kSessionFormatVersion) {
      if (!env.has_seq || env.seq != expected_seq) {
        if (!ignore_error) {
          fatal_err = Error::make(ErrorDomain::Format, "NON_CONTIGUOUS_SEQ",
                                  "Session log seq gap at index " + std::to_string(expected_seq));
        }
        return false;
      }
      if (!isKnownSessionEventType(env.type) && !isPluginRecordType(env.type) && !env.ignorable) {
        if (!ignore_error) {
          fatal_err = Error::make(ErrorDomain::Format, "UNKNOWN_REQUIRED_EVENT",
                                  "Unrecognized non-ignorable session event type: " + std::string(env.type));
        }
        return false;
      }
    }
    env.seq = expected_seq;

    if (env.type == "session/end-seed") {
      // 仅对极少数 session/end-seed 事件解析 JSON，准确识别带空白格式的 inherited:true
      auto parsed_seed = parseEventLine(line, index->source_version);
      if (parsed_seed && parsed_seed.value().data.is_object() &&
          parsed_seed.value().data.value("inherited", false)) {
        index->inherited_event_count = expected_seq;
        index->latest_inherited_seed_seq = expected_seq;
      }
    }

    // 同步维护轮次边界表（含紧邻前导轮间事件，如压缩检查点，确保按轮范围加载不丢边界节点）
    if (env.type == "turn/start") {
      in_turn = true;
      cur_turn = env.has_data_turn ? env.data_turn : (cur_turn + 1);
      LogTurnIndexEntry te;
      te.turn = cur_turn;
      te.start_seq = (pending_pre_turn_seq != UINT64_MAX) ? pending_pre_turn_seq : expected_seq;
      te.end_seq = expected_seq;
      te.start_frame = (pending_pre_turn_frame != UINT32_MAX) ? pending_pre_turn_frame : frame_idx;
      te.end_frame = frame_idx;
      te.event_count = 1;
      te.raw_bytes = static_cast<uint32_t>(std::min<size_t>(line.size(), UINT32_MAX));
      index->turns.push_back(te);
      pending_pre_turn_frame = UINT32_MAX;
      pending_pre_turn_seq = UINT64_MAX;
    } else if (!in_turn && !index->turns.empty()) {
      // 轮间事件（turn/end 之后、下一 turn/start 之前）挂入下一轮前导锚点
      if (pending_pre_turn_frame == UINT32_MAX) {
        pending_pre_turn_frame = frame_idx;
        pending_pre_turn_seq = expected_seq;
      }
    } else if (!index->turns.empty()) {
      auto& back = index->turns.back();
      back.end_seq = expected_seq;
      back.end_frame = frame_idx;
      ++back.event_count;
      const uint64_t next_b = static_cast<uint64_t>(back.raw_bytes) + line.size();
      back.raw_bytes = static_cast<uint32_t>(std::min<uint64_t>(next_b, UINT32_MAX));
      if (env.type == "turn/end") {
        in_turn = false;
      }
    } else {
      // 第 1 轮开始前的首部事件挂为第 1 轮前导
      if (pending_pre_turn_frame == UINT32_MAX) {
        pending_pre_turn_frame = frame_idx;
        pending_pre_turn_seq = expected_seq;
      }
    }

    ++index->event_count;
    if (on_line && !on_line(env, line, frame_idx, index->source_version)) {
      caller_stopped = true;
      return false;
    }
    return true;
  };

  if (comp == LogCompression::Zstd) {
    uint64_t count_before_last_frame = 0;
    const size_t est_frames = std::min<size_t>(static_cast<size_t>(effective_bytes / 512u) + 8u, 32768u);
    index->frames.reserve(est_frames);
    index->frame_first_seq.reserve(est_frames);
    auto zsum = forEachZstdFileFrameWithSpan(
        native_path,
        [&](size_t frame_idx, const ZstdFrameSpan& span, std::string_view text) -> bool {
          index->frames.push_back(span);
          index->frame_first_seq.push_back(index->event_count);
          if (frame_idx == 0) {
            const size_t first_nl = text.find('\n');
            if (text.empty() || first_nl == std::string_view::npos || first_nl != text.size() - 1) {
              fatal_err = Error::make(ErrorDomain::Format, "CORRUPT_HEADER_FRAME",
                                      "First Zstd frame must contain exactly one header line");
              return false;
            }
            auto hdr = parseHeaderLine(text.substr(0, first_nl));
            if (!hdr) {
              fatal_err = hdr.error();
              return false;
            }
            index->source_version = hdr.value().version;
            index->header = std::move(hdr.value());
            index->header.version = kSessionFormatVersion;
            header_parsed = true;
            return true;
          }

          count_before_last_frame = index->event_count;
          size_t start = 0;
          while (start < text.size()) {
            size_t end = text.find('\n', start);
            if (end == std::string_view::npos) end = text.size();
            if (end > start) {
              if (!consumeEnvelopeLine(text.substr(start, end - start),
                                       static_cast<uint32_t>(frame_idx), span.is_salvaged_tail)) {
                return span.is_salvaged_tail && !caller_stopped;
              }
            }
            start = end + 1;
          }
          return true;
        },
        effective_bytes);
    if (!zsum) {
      return zsum.error();
    }
    index->had_torn_tail = zsum.value().has_torn_tail;
    index->committed_bytes = zsum.value().committed_bytes;
    index->committed_event_count =
        zsum.value().salvaged_tail_frame ? count_before_last_frame : index->event_count;
  } else {
    // 纯文本 .jsonl 按 256 KiB 有界流式读取，并按 64 KiB 逻辑分块记录偏移，统一复用帧表按区间 seek 逻辑
    std::ifstream in(native_path, std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Failed to open session log");
    }
    constexpr size_t kChunkBytes = 256u * 1024u;
    constexpr uint64_t kPlainChunkBytes = 64u * 1024u;
    std::string buf;
    buf.reserve(kChunkBytes);
    std::string chunk(kChunkBytes, '\0');
    uint64_t file_pos = 0;
    uint64_t line_start = 0;
    size_t line_idx = 0;
    uint64_t chunk_start = 0;
    index->frames.push_back(ZstdFrameSpan{0u, 0u, false});
    index->frame_first_seq.push_back(0u);

    bool stop_plain = false;
    while (file_pos < effective_bytes && !stop_plain) {
      const size_t want = static_cast<size_t>(std::min<uint64_t>(effective_bytes - file_pos, kChunkBytes));
      in.read(chunk.data(), static_cast<std::streamsize>(want));
      const auto got = in.gcount();
      if (got <= 0) break;
      const size_t scan_from = buf.size();
      buf.append(chunk.data(), static_cast<size_t>(got));
      file_pos += static_cast<uint64_t>(got);

      size_t pos = 0;
      size_t search_pos = scan_from;
      while (pos < buf.size()) {
        const size_t nl = buf.find('\n', search_pos);
        if (nl == std::string::npos) break;
        const uint64_t cur_start = line_start;
        const uint64_t next_off = line_start + static_cast<uint64_t>(nl - pos + 1);
        index->committed_bytes = static_cast<size_t>(next_off);
        if (nl > pos) {
          const std::string_view ln = std::string_view(buf).substr(pos, nl - pos);
          if (line_idx == 0) {
            auto hdr = parseHeaderLine(ln);
            if (!hdr) {
              fatal_err = hdr.error();
              stop_plain = true;
              break;
            }
            index->source_version = hdr.value().version;
            index->header = std::move(hdr.value());
            index->header.version = kSessionFormatVersion;
            header_parsed = true;
            index->frames[0].compressed_size = static_cast<uint32_t>(next_off);
            chunk_start = next_off;
            index->frames.push_back(ZstdFrameSpan{chunk_start, 0u, false});
            index->frame_first_seq.push_back(0u);
          } else {
            if (cur_start - chunk_start >= kPlainChunkBytes && index->frames.back().compressed_size > 0) {
              chunk_start = cur_start;
              index->frames.push_back(ZstdFrameSpan{chunk_start, 0u, false});
              index->frame_first_seq.push_back(index->event_count);
            }
            index->frames.back().compressed_size = static_cast<uint32_t>(next_off - chunk_start);
            const uint32_t cur_chunk = static_cast<uint32_t>(index->frames.size() - 1);
            if (!consumeEnvelopeLine(ln, cur_chunk, false)) {
              stop_plain = true;
              break;
            }
          }
          ++line_idx;
        }
        line_start = next_off;
        pos = nl + 1;
        search_pos = pos;
      }
      if (pos > 0) {
        buf.erase(0, pos);
        if (buf.capacity() > 1024u * 1024u && buf.size() <= kChunkBytes) {
          std::string fresh;
          fresh.reserve(kChunkBytes);
          fresh.assign(buf);
          buf.swap(fresh);
        }
      }
    }
    if (!stop_plain && !buf.empty()) {
      index->had_torn_tail = true;
      index->committed_bytes = static_cast<size_t>(line_start);
    }
    index->committed_event_count = index->event_count;
  }

  // 若末尾存在轮后残留事件（如 turn/end 后的 feedback/message-put），并入末轮范围
  if (!index->turns.empty() && pending_pre_turn_frame != UINT32_MAX) {
    index->turns.back().end_seq = index->event_count > 0 ? (index->event_count - 1) : index->turns.back().end_seq;
    index->turns.back().end_frame = static_cast<uint32_t>(index->frames.size() - 1);
  }

  if (fatal_err.has_value()) return *fatal_err;
  if (caller_stopped) {
    return Error::make(ErrorDomain::Cancelled, "SESSION_LOAD_SUPERSEDED", "Session scan cancelled");
  }
  if (!header_parsed) {
    return Error::make(ErrorDomain::Format, "EMPTY_LOG", "Session log has no header");
  }
  return index;
}

Result<void> SessionStore::readSessionTurnRange(
    const SessionLogIndex& index,
    int from_turn,
    int to_turn,
    const std::function<bool(SessionEvent&&)>& on_event) const {
  if (index.turns.empty() || index.frames.empty() || from_turn > to_turn) {
    return {};
  }

  uint64_t range_start_seq = UINT64_MAX;
  uint64_t range_end_seq = 0;
  uint32_t start_frame = UINT32_MAX;
  uint32_t end_frame = 0;
  for (const auto& t : index.turns) {
    if (t.turn < from_turn || t.turn > to_turn) continue;
    range_start_seq = std::min(range_start_seq, t.start_seq);
    range_end_seq = std::max(range_end_seq, t.end_seq);
    start_frame = std::min(start_frame, t.start_frame);
    end_frame = std::max(end_frame, t.end_frame);
  }
  if (range_start_seq == UINT64_MAX || start_frame >= index.frames.size()) {
    return {};
  }
  end_frame = std::min<uint32_t>(end_frame, static_cast<uint32_t>(index.frames.size() - 1));

  const auto native_path = toNativeLongPath(index.log_path);
  const int src_ver = index.source_version;
  std::optional<Error> fatal_err;
  bool stopped = false;
  uint64_t running_seq = (start_frame < index.frame_first_seq.size()) ? index.frame_first_seq[start_frame] : 0u;

  auto handleFrameText = [&](std::string_view text) -> bool {
    size_t pos = 0;
    while (pos < text.size()) {
      size_t end = text.find('\n', pos);
      if (end == std::string_view::npos) end = text.size();
      if (end > pos) {
        const std::string_view ln = text.substr(pos, end - pos);
        const uint64_t cur_seq = running_seq++;
        if (cur_seq < range_start_seq) {
          pos = end + 1;
          continue;
        }
        if (cur_seq > range_end_seq) {
          stopped = true;
          return false;
        }
        auto parsed = parseEventLine(ln, src_ver);
        if (!parsed) {
          fatal_err = parsed.error();
          return false;
        }
        parsed.value().seq = cur_seq;
        if (on_event && !on_event(std::move(parsed.value()))) {
          stopped = true;
          return false;
        }
      }
      pos = end + 1;
    }
    return true;
  };

  if (index.is_zstd) {
    const std::span<const ZstdFrameSpan> slice(
        index.frames.data() + start_frame, static_cast<size_t>(end_frame - start_frame + 1));
    auto res = decompressZstdFileFrameRange(
        native_path, slice, [&](size_t, std::string_view frame_text) -> bool {
          return handleFrameText(frame_text);
        });
    if (!res) return res.error();
  } else {
    const uint64_t start_off = index.frames[start_frame].file_offset;
    const uint64_t end_off = index.frames[end_frame].file_offset + index.frames[end_frame].compressed_size;
    if (end_off > start_off) {
      std::ifstream in(native_path, std::ios::binary);
      if (!in.is_open()) {
        return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Failed to open plain session log for range read");
      }
      std::string buf(static_cast<size_t>(end_off - start_off), '\0');
      in.seekg(static_cast<std::streamoff>(start_off), std::ios::beg);
      in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
      if (!in) {
        return Error::make(ErrorDomain::Io, "READ_FAILED", "Failed to read plain session log range");
      }
      (void)handleFrameText(buf);
    }
  }

  if (fatal_err.has_value() && !stopped) return *fatal_err;
  return {};
}

Result<LoadedSession> SessionStore::readSession(const std::filesystem::path& log_path) const {
  std::error_code ec;
  const auto native_path = toNativeLongPath(log_path);
  const auto clean_path = stripNativeLongPathPrefix(log_path);
  const uint64_t fsize = std::filesystem::file_size(native_path, ec);
  const auto mtime = std::filesystem::last_write_time(native_path, ec);
  const int64_t mtime_ns = ec ? 0 : mtime.time_since_epoch().count();

  {
    std::scoped_lock lk(memo_mu_);
    for (const auto& entry : cold_memo_) {
      if (entry.path == clean_path && entry.file_size == fsize && entry.mtime_ns == mtime_ns) {
        return entry.loaded;
      }
    }
  }

  LoadedSession loaded;
  auto meta = scanSession(native_path, [&](SessionEvent&& ev) {
    loaded.events.push_back(std::move(ev));
    return true;
  });
  if (!meta) return meta.error();

  loaded.header = std::move(meta.value().header);
  loaded.source_version = meta.value().source_version;
  loaded.inherited_event_count = meta.value().inherited_event_count;
  loaded.committed_event_count = meta.value().committed_event_count;
  loaded.had_torn_tail = meta.value().had_torn_tail;
  loaded.committed_bytes = meta.value().committed_bytes;
  loaded.log_path = clean_path;

  // 旧格式（v0–v3）冷读：走 openForWrite 的相邻迁移链把日志原子升级到 v4，再读迁移产物（logPath 指向 v4）。
  // 迁移失败（写租约被占、只读盘、冲突…）时保留上面的只读解码结果，不影响读取。
  if (loaded.source_version < kSessionFormatVersion) {
    auto wh = const_cast<SessionStore*>(this)->openForWrite(clean_path);
    if (wh) {
      if (auto v4 = readSession(wh.value().logPath()); v4) return std::move(v4.value());
    }
  }

  if (fsize <= 256u * 1024u && loaded.events.size() <= 800) {
    std::scoped_lock lk(memo_mu_);
    if (cold_memo_.size() >= 2) {
      cold_memo_.pop_front();
    }
    cold_memo_.push_back(MemoEntry{clean_path, fsize, mtime_ns, loaded});
  }
  return loaded;
}

Result<LoadedSession> SessionStore::readSessionById(const std::optional<std::string>& cwd,
                                                    std::string_view session_id) const {
  if (session_id.empty()) {
    return Error::make(ErrorDomain::Format, "INVALID_SESSION_ID", "Session id cannot be empty");
  }
  const auto dir = sessionDir(root_, cwd, session_id);
  auto latest = findLatestGenerationInDir(dir);
  if (!latest.has_value()) {
    return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND",
                       "Session not found: " + std::string(session_id));
  }
  return readSession(latest->path);
}

namespace {

// 将 header 与完整事件序列编码为单份 v4 日志字节（首帧独占 header 行，事件按预算分帧），供 fork 一次性原子发布。
Result<std::string> encodeCompleteSessionLog(const SessionHeader& header,
                                             const std::vector<SessionEvent>& events,
                                             LogCompression compression) {
  const std::string header_line =
      SessionStore::serializeHeader(header).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
  std::string out;
  if (compression == LogCompression::Zstd) {
    auto first = compressZstdFrame(header_line);
    if (!first) return first.error();
    out = std::move(first.value());
  } else {
    out = header_line;
  }
  if (events.empty()) return out;

  constexpr size_t kSoftFrameBytes = 32u * 1024u;
  constexpr size_t kHardFrameBytes = 128u * 1024u;
  constexpr size_t kHardFrameEvents = 128u;
  std::string frame_plain;
  frame_plain.reserve(kSoftFrameBytes + 4096u);
  size_t frame_events = 0;
  auto flushFrame = [&]() -> Result<void> {
    if (frame_plain.empty()) return Result<void>::success();
    if (compression == LogCompression::Zstd) {
      auto zframe = compressZstdFrame(frame_plain);
      if (!zframe) return zframe.error();
      out.append(zframe.value());
    } else {
      out.append(frame_plain);
    }
    frame_plain.clear();
    frame_events = 0;
    return Result<void>::success();
  };
  SessionSeq expected = 0;
  for (size_t i = 0; i < events.size(); ++i) {
    const auto& ev = events[i];
    if (ev.seq != expected) {
      return Error::make(ErrorDomain::Format, "NON_CONTIGUOUS_SEQ",
                         "Expected seq " + std::to_string(expected) + " but got " + std::to_string(ev.seq));
    }
    if (isSurfaceEventType(ev.type) && std::holds_alternative<std::monostate>(ev.surface_op)) {
      return Error::make(ErrorDomain::Format, "MISSING_SURFACE_OP", "Surface event missing surfaceOp: " + ev.type);
    }
    frame_plain.append(SessionStore::serializeEvent(ev).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    frame_plain.push_back('\n');
    ++expected;
    ++frame_events;
    const bool at_boundary = (ev.type == "turn/end" || ev.type == "session/end-seed");
    const bool should_cut = (at_boundary && frame_plain.size() >= kSoftFrameBytes) ||
                            frame_plain.size() >= kHardFrameBytes || frame_events >= kHardFrameEvents ||
                            (i + 1 == events.size());
    if (should_cut) {
      if (auto fr = flushFrame(); !fr) return fr.error();
    }
  }
  return out;
}

}  // namespace

Result<SessionWriteHandle> SessionStore::createSession(const SessionHeader& header,
                                                       const std::vector<SessionEvent>& initial_events,
                                                       const SessionCreateOptions& options) {
  if (header.id.empty()) {
    return Error::make(ErrorDomain::Format, "INVALID_SESSION_ID", "Session id cannot be empty");
  }
  const uint64_t inherited_count = options.inherited_event_count.value_or(0);
  // 请求校验先于任何目录/文件副作用：失败不得留下 child 目录或半成品日志。
  if (options.parent_source.has_value()) {
    const auto& source = *options.parent_source;
    if (!initial_events.empty()) {
      return Error::make(ErrorDomain::Format, "SESSION_FORK_INVALID_REQUEST",
                         "Fork creation requires continuation inside parent_source and empty initial_events");
    }
    if (!header.is_seeded && inherited_count != 0) {
      return Error::make(ErrorDomain::Format, "SESSION_SEED_INHERITED_COUNT_MISMATCH",
                         "Unseeded session inherited event count must be 0");
    }
    if (header.is_seeded &&
        (!options.inherited_event_count.has_value() || *options.inherited_event_count != source.end_seq)) {
      return Error::make(ErrorDomain::Format, "SESSION_FORK_INHERITED_COUNT_MISMATCH",
                         "Session " + header.id + ": fork inherits " +
                             std::to_string(options.inherited_event_count.value_or(0)) +
                             " events but shares " + std::to_string(source.end_seq) + " with its parent");
    }
    SessionSeq expected = static_cast<SessionSeq>(source.end_seq);
    for (const auto& ev : source.continuation) {
      if (ev.seq != expected) {
        return Error::make(ErrorDomain::Format, "NON_CONTIGUOUS_SEQ",
                           "Expected seq " + std::to_string(expected) + " but got " + std::to_string(ev.seq));
      }
      ++expected;
    }
    if (header.is_seeded) {
      const bool marker = !source.continuation.empty() &&
                          source.continuation[0].type == "session/end-seed" &&
                          source.continuation[0].data.is_object() &&
                          source.continuation[0].data.value("inherited", false);
      if (!marker) {
        return Error::make(ErrorDomain::Format, "SESSION_FORK_MISSING_INHERITED_MARKER",
                           "Fork continuation must start with session/end-seed {inherited:true} at seq " +
                               std::to_string(source.end_seq));
      }
    }
  } else {
    SessionSeq expected = 0;
    std::optional<uint64_t> last_inherited;
    for (const auto& ev : initial_events) {
      if (ev.seq != expected) {
        return Error::make(ErrorDomain::Format, "NON_CONTIGUOUS_SEQ",
                           "Expected seq " + std::to_string(expected) + " but got " + std::to_string(ev.seq));
      }
      if (ev.type == "session/end-seed" && ev.data.is_object() && ev.data.value("inherited", false)) {
        if (!header.is_seeded) {
          return Error::make(ErrorDomain::Format, "SESSION_SEED_MARKER_INVALID",
                             "Unseeded session seed must not contain an inherited end-seed marker");
        }
        last_inherited = ev.seq;
      }
      ++expected;
    }
    if (header.is_seeded) {
      if (!options.inherited_event_count.has_value() || !last_inherited.has_value() ||
          *options.inherited_event_count != *last_inherited) {
        return Error::make(ErrorDomain::Format, "SESSION_SEED_INHERITED_COUNT_MISMATCH",
                           "Seeded session inherited event count must equal the last inherited end-seed marker seq");
      }
    } else if (options.inherited_event_count.has_value() && *options.inherited_event_count != 0) {
      return Error::make(ErrorDomain::Format, "SESSION_SEED_INHERITED_COUNT_MISMATCH",
                         "Unseeded session inherited event count must be 0");
    }
  }

  auto claim = shared_->tryClaim(header.id, shared_);
  if (!claim) {
    return Error::make(ErrorDomain::LockContention, "SESSION_ALREADY_OWNED",
                       "Session " + header.id + " is already owned by this process",
                       /*retryable=*/true);
  }

  // Fork 父源读取与校验仍先于创建 child 目录；只取父已提交前缀。
  std::vector<SessionEvent> parent_prefix;
  std::vector<SessionEvent> continuation;
  if (options.parent_source.has_value()) {
    const auto& source = *options.parent_source;
    auto parent = findSessionById(source.session_id);
    if (!parent.has_value()) {
      return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND",
                         "Parent session not found: " + source.session_id);
    }
    auto loaded = readSession(parent->log_path);
    if (!loaded) return loaded.error();
    const auto& lev = loaded.value();
    const size_t stored_count = std::min(lev.events.size(),
                                         static_cast<size_t>(lev.committed_event_count));
    if (source.end_seq > stored_count) {
      return Error::make(ErrorDomain::Format, "SESSION_FORK_PREFIX_NOT_PERSISTED",
                         "Parent Session \"" + source.session_id + "\" is not persisted through " +
                             std::to_string(source.end_seq) + " events");
    }
    parent_prefix.assign(lev.events.begin(),
                         lev.events.begin() + static_cast<std::ptrdiff_t>(source.end_seq));
    continuation = source.continuation;
  }

  SessionHeader normalized = header;
  normalized.version = kSessionFormatVersion;
  const auto dir = sessionDir(root_, normalized.cwd, normalized.id);
  std::error_code ec;
  const bool dir_existed = std::filesystem::exists(toNativeLongPath(dir), ec) && !ec;
  auto lease = SessionWriteLease::tryAcquire(dir);
  if (!lease) return lease.error();

  const auto log_path = dir / generationLogFilename(kSessionFormatVersion, compression_);
  if (std::filesystem::exists(toNativeLongPath(log_path), ec)) {
    return Error::make(ErrorDomain::Io, "SESSION_ALREADY_EXISTS",
                       "Session log already exists: " + header.id);
  }

  SessionWriteHandle handle;
  if (options.parent_source.has_value()) {
    std::vector<SessionEvent> history;
    history.reserve(parent_prefix.size() + continuation.size());
    history.insert(history.end(), parent_prefix.begin(), parent_prefix.end());
    history.insert(history.end(), continuation.begin(), continuation.end());
    auto cleanup_new_dir = [&]() {
      if (dir_existed) return;
      lease.value().release();
      std::error_code rec;
      std::filesystem::remove_all(toNativeLongPath(dir), rec);
    };
    auto blob = encodeCompleteSessionLog(normalized, history, compression_);
    if (!blob) {
      cleanup_new_dir();
      return blob.error();
    }
    auto wr = writeFileAtomic(log_path, blob.value(), false);
    if (!wr) {
      cleanup_new_dir();
      return wr.error();
    }
    handle.header_ = std::move(normalized);
    handle.log_path_ = log_path;
    handle.compression_ = compression_;
    handle.lease_ = std::move(lease.value());
    handle.next_seq_ = static_cast<SessionSeq>(history.size());
    handle.shared_ = shared_;
    handle.claim_ = claim;
    shared_->notifier.notify(handle.header_.id);
    return handle;
  }

  const std::string header_line = serializeHeader(normalized).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
  std::string initial_bytes;
  if (compression_ == LogCompression::Zstd) {
    auto f0 = compressZstdFrame(header_line);
    if (!f0) return f0.error();
    initial_bytes = std::move(f0.value());
  } else {
    initial_bytes = header_line;
  }
  auto wr = writeFileAtomic(log_path, initial_bytes, false);
  if (!wr) return wr.error();

  handle.header_ = std::move(normalized);
  handle.log_path_ = log_path;
  handle.compression_ = compression_;
  handle.lease_ = std::move(lease.value());
  handle.next_seq_ = 0;
  handle.shared_ = shared_;
  handle.claim_ = claim;

  if (!initial_events.empty()) {
    auto app = handle.appendEvents(initial_events);
    if (!app) return app.error();
  } else {
    shared_->notifier.notify(handle.header_.id);
  }
  return handle;
}

}  // namespace dsh::compat
