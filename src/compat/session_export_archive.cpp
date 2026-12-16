#include "compat/session_export.h"

#include "base/log.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "compat/zip_archive.h"

#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>

namespace dsh::compat {

namespace {

constexpr std::string_view kCanonicalLogFilename = "session.v4.jsonl";
constexpr std::string_view kMissingAttachmentsFilename = "attachments-missing.txt";

std::string safeSessionIdSegment(std::string_view id) {
  std::string out;
  out.reserve(id.size());
  for (unsigned char c : id) {
    const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-';
    out.push_back(safe ? static_cast<char>(c) : '_');
  }
  return out.empty() ? std::string("session") : out;
}

// 依据规范 MIME 类型推导归档扩展名；未知类型统一回退 .bin，避免误标为 .png
std::string mediaExtensionFromType(std::string_view media_type) {
  const size_t semi = media_type.find(';');
  std::string_view core = (semi == std::string_view::npos) ? media_type : media_type.substr(0, semi);
  while (!core.empty() && (core.front() == ' ' || core.front() == '\t')) core.remove_prefix(1);
  while (!core.empty() && (core.back() == ' ' || core.back() == '\t')) core.remove_suffix(1);

  std::string low(core);
  for (char& c : low) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (low == "image/png") return "png";
  if (low == "image/jpeg" || low == "image/jpg") return "jpg";
  if (low == "image/webp") return "webp";
  if (low == "image/gif") return "gif";
  if (low == "image/svg+xml") return "svg";
  if (low == "image/bmp" || low == "image/x-ms-bmp") return "bmp";
  if (low == "image/avif") return "avif";
  if (low == "image/tiff" || low == "image/tif") return "tiff";
  return "bin";
}

std::string firstStringField(const nlohmann::json& obj, std::initializer_list<const char*> keys) {
  if (!obj.is_object()) return {};
  for (const char* key : keys) {
    auto it = obj.find(key);
    if (it != obj.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
      return it->get<std::string>();
    }
  }
  return {};
}

nlohmann::json serializeCanonicalEvent(const SessionEvent& ev) {
  if (ev.type == "tool/result" && !ev.packed_tool_content.empty()) {
    SessionEvent unpacked = ev;
    (void)SessionStore::restoreToolResultContentInPlace(unpacked);
    return SessionStore::serializeEvent(unpacked);
  }
  return SessionStore::serializeEvent(ev);
}

struct ArchiveImageRef {
  std::string bare_hex;
  std::string zip_path;
};

struct ArchiveFileRef {
  std::string bare_hex;
  std::string safe_leaf;
  std::string zip_path;
};

// 收集规范 V4 会话事件中引用的图片与文件附件，按内容寻址与归档路径去重并记录无效条目
struct ArchiveAttachmentCollector {
  std::vector<ArchiveImageRef> images;
  std::vector<ArchiveFileRef> files;
  std::vector<std::pair<std::string, std::string>> missing;
  std::unordered_set<std::string> seen_images;
  std::unordered_set<std::string> seen_files;
  std::unordered_set<std::string> seen_missing;

  static constexpr int kMaxContentNestDepth = 8;

  void addMissing(std::string zip_path, std::string reason) {
    if (seen_missing.insert(zip_path).second) {
      missing.emplace_back(std::move(zip_path), std::move(reason));
    }
  }

  void collectContentBlocks(const nlohmann::json& content, int depth = 0) {
    if (depth > kMaxContentNestDepth || !content.is_array()) return;
    for (const auto& blk : content) {
      if (!blk.is_object()) continue;
      const std::string bt = blk.value("type", std::string{});
      if (bt == "image") {
        const nlohmann::json& att =
            (blk.contains("attachment") && blk["attachment"].is_object()) ? blk["attachment"] : blk;
        const std::string raw_id = firstStringField(att, {"attachmentId", "attachment_id", "id", "sha256"});
        if (raw_id.empty()) continue;
        const std::string ext = mediaExtensionFromType(firstStringField(att, {"mediaType", "media_type", "mimeType"}));
        const std::string hex = bareAttachmentHex(raw_id);
        if (hex.empty()) {
          addMissing("media/" + safeSessionIdSegment(raw_id) + "." + ext, "invalid attachment id");
          continue;
        }
        if (seen_images.insert(hex).second) {
          images.push_back(ArchiveImageRef{hex, "media/" + hex + "." + ext});
        }
      } else if (bt == "file") {
        const nlohmann::json& att =
            (blk.contains("attachment") && blk["attachment"].is_object()) ? blk["attachment"] : blk;
        const std::string raw_id = firstStringField(att, {"attachmentId", "attachment_id", "id", "sha256"});
        if (raw_id.empty()) continue;
        const std::string safe_leaf = sanitizeFileLeafName(firstStringField(att, {"name", "fileName", "filename"}));
        const std::string hex = bareAttachmentHex(raw_id);
        if (hex.empty()) {
          addMissing("files/invalid/" + safe_leaf, "invalid attachment id");
          continue;
        }
        std::string zip_path = "files/" + hex.substr(0, 2) + "/" + hex + "/" + safe_leaf;
        if (seen_files.insert(zip_path).second) {
          files.push_back(ArchiveFileRef{hex, safe_leaf, std::move(zip_path)});
        }
      } else if (bt == "tool-result" || bt == "tool_result") {
        // 递归扫描嵌套工具结果块内的图像与文件附件（有界深度防御畸形载荷）
        if (blk.contains("content") && blk["content"].is_array()) {
          collectContentBlocks(blk["content"], depth + 1);
        }
      }
    }
  }

  // 严格扫描 V4 声明式内容字段与 assistant stream block-end 块，忽略无关载荷
  void collectEvent(const SessionEvent& ev) {
    if (!ev.data.is_object()) return;
    const auto& d = ev.data;
    auto scanDirectAndNested = [&]() {
      if (d.contains("content")) collectContentBlocks(d["content"]);
      if (d.contains("message") && d["message"].is_object() && d["message"].contains("content")) {
        collectContentBlocks(d["message"]["content"]);
      }
    };
    auto scanStreamBlockEnds = [&]() {
      if (!d.contains("stream") || !d["stream"].is_array()) return;
      for (const auto& rec : d["stream"]) {
        if (!rec.is_object() || rec.value("type", std::string{}) != "chunk") continue;
        if (!rec.contains("chunk") || !rec["chunk"].is_object()) continue;
        const auto& ch = rec["chunk"];
        if (ch.value("type", std::string{}) == "block-end" && ch.contains("block") && ch["block"].is_object()) {
          collectContentBlocks(nlohmann::json::array({ch["block"]}));
        }
      }
    };

    if (ev.type == "user/message" || ev.type == "tool/ptc-dispatch" ||
        ev.type == "system/message" || ev.type == "developer/message" ||
        ev.type == "team/message/queued") {
      scanDirectAndNested();
    } else if (ev.type == "tool/result") {
      if (!ev.packed_tool_content.empty()) {
        collectContentBlocks(SessionStore::unpackToolResultContent(ev));
      }
      scanDirectAndNested();
    } else if (ev.type == "agent/inbox/spliced") {
      if (d.contains("inserted") && d["inserted"].is_array()) {
        for (const auto& msg : d["inserted"]) {
          if (msg.is_object() && msg.contains("content")) collectContentBlocks(msg["content"]);
        }
      }
    } else if (ev.type == "compaction/summary") {
      if (d.contains("summary")) collectContentBlocks(d["summary"]);
      if (d.contains("rawOutput")) collectContentBlocks(d["rawOutput"]);
    } else if (ev.type == "assistant/message" || ev.type == "assistant/attempt") {
      scanDirectAndNested();
      scanStreamBlockEnds();
    }
  }
};

// 通过 AttachmentStore 规范路径接口依次定位文件附件：files 硬链别名 > file-objects 对象 > objects 兼容对象
std::optional<std::filesystem::path> resolveFileAttachmentHostPath(const AttachmentStore& attachments,
                                                                   std::string_view bare_hex,
                                                                   std::string_view safe_leaf) {
  const std::filesystem::path candidates[] = {
      attachments.fileHostPath(bare_hex, safe_leaf),
      attachments.fileObjectPath(bare_hex),
      attachments.objectPath(bare_hex),
  };
  std::error_code ec;
  for (const auto& cand : candidates) {
    ec.clear();
    if (std::filesystem::is_regular_file(toNativeLongPath(cand), ec) && !ec) {
      return cand;
    }
  }
  return std::nullopt;
}

}  // namespace

std::string sessionArchiveZipFilename(std::string_view session_id) {
  return "dsh-session-" + safeSessionIdSegment(session_id) + ".zip";
}

Result<SessionArchiveExportStats> exportSessionArchiveZip(
    const SessionArchiveExportInput& input,
    const std::filesystem::path& out_zip_path) {
  auto writer_res = ZipStreamWriter::open(out_zip_path);
  if (!writer_res) return writer_res.error();
  auto& writer = writer_res.value();

  SessionArchiveExportStats stats;
  ArchiveAttachmentCollector collector;

  // 逐行流式序列化 JSONL 直推 deflate 压缩流，同步采集附件引用，消除整份日志双倍内存峰值
  auto writeJsonlEntry = [&](std::string_view zip_path, const SessionArchiveEntry& entry) -> Result<void> {
    auto wr = writer.addStreamedEntry(
        zip_path,
        [&](const std::function<Result<void>(std::span<const uint8_t>)>& sink) -> Result<void> {
          auto pushLine = [&](const nlohmann::json& obj) -> Result<void> {
            std::string line = obj.dump();
            line.push_back('\n');
            return sink(std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(line.data()), line.size()));
          };
          if (auto hr = pushLine(SessionStore::serializeHeader(entry.header)); !hr) {
            return hr.error();
          }
          for (const auto& ev : entry.events) {
            collector.collectEvent(ev);
            if (auto er = pushLine(serializeCanonicalEvent(ev)); !er) {
              return er.error();
            }
          }
          return Result<void>::success();
        },
        false);
    if (!wr) return wr.error();
    ++stats.session_count;
    return Result<void>::success();
  };

  // 1) 写入根会话规范 V4 日志
  if (auto rr = writeJsonlEntry(kCanonicalLogFilename, input.root); !rr) {
    return rr.error();
  }

  // 2) 写入全部去重后的子代理规范 V4 日志；不同原始 ID 净化后撞名时自动追加 _2/_3 去重后缀
  std::unordered_set<std::string> seen_ids;
  if (!input.root.header.id.empty()) seen_ids.insert(input.root.header.id);
  std::unordered_set<std::string> seen_sub_paths;
  for (const auto& sub : input.subagents) {
    if (sub.header.id.empty() || !seen_ids.insert(sub.header.id).second) continue;
    const std::string base_seg = safeSessionIdSegment(sub.header.id);
    std::string sub_path = "subagents/" + base_seg + "/" + std::string(kCanonicalLogFilename);
    if (seen_sub_paths.contains(sub_path)) {
      size_t suffix = 2;
      do {
        sub_path = "subagents/" + base_seg + "_" + std::to_string(suffix++) + "/" + std::string(kCanonicalLogFilename);
      } while (seen_sub_paths.contains(sub_path));
      DSH_LOG_WARN("session_export",
                   "Subagent sanitized id collision for '" + sub.header.id +
                       "'; deduplicated archive path to '" + sub_path + "'");
    }
    seen_sub_paths.insert(sub_path);
    if (auto sr = writeJsonlEntry(sub_path, sub); !sr) {
      return sr.error();
    }
  }

  // 3) 流式写入图片附件（已压缩位图走 Store，未压缩/文本类如 SVG/BMP/未知 bin 走 Deflate）
  for (const auto& img : collector.images) {
    if (input.attachments == nullptr) {
      collector.addMissing(img.zip_path, "attachment store unavailable");
      continue;
    }
    const auto host_path = input.attachments->objectPath(img.bare_hex);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(toNativeLongPath(host_path), ec) || ec) {
      collector.addMissing(img.zip_path, "attachment object not found");
      continue;
    }
    const bool store_only = isPrecompressedZipPath(img.zip_path);
    if (auto wr = writer.addFileEntry(img.zip_path, host_path, store_only); !wr) {
      if (wr.error().code == "ZIP_OPEN_SRC_FAILED") {
        collector.addMissing(img.zip_path, wr.error().message);
        continue;
      }
      return wr.error();
    }
    ++stats.media_count;
  }

  // 4) 流式写入文件附件（复用 isPrecompressedZipPath 自动选择 Store 或 Deflate）
  for (const auto& file : collector.files) {
    if (input.attachments == nullptr) {
      collector.addMissing(file.zip_path, "attachment store unavailable");
      continue;
    }
    const auto host_path = resolveFileAttachmentHostPath(*input.attachments, file.bare_hex, file.safe_leaf);
    if (!host_path.has_value()) {
      collector.addMissing(file.zip_path, "attachment file not found");
      continue;
    }
    const bool store_only = isPrecompressedZipPath(file.safe_leaf);
    if (auto wr = writer.addFileEntry(file.zip_path, *host_path, store_only); !wr) {
      if (wr.error().code == "ZIP_OPEN_SRC_FAILED") {
        collector.addMissing(file.zip_path, wr.error().message);
        continue;
      }
      return wr.error();
    }
    ++stats.file_count;
  }

  // 5) 存在缺失附件时汇总写入 attachments-missing.txt，不中断归档导出
  if (!collector.missing.empty()) {
    std::string missing_txt;
    for (const auto& [path, reason] : collector.missing) {
      missing_txt.append(path).push_back('\t');
      missing_txt.append(reason).push_back('\n');
    }
    const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(missing_txt.data()), missing_txt.size());
    if (auto wr = writer.addBufferEntry(kMissingAttachmentsFilename, bytes, false); !wr) {
      return wr.error();
    }
    stats.missing_attachment_count = collector.missing.size();
  }

  if (auto fr = writer.finish(); !fr) {
    return fr.error();
  }
  stats.archive_bytes = writer.bytesWritten();
  return stats;
}

}  // namespace dsh::compat
