#pragma once

#include "base/result.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

struct ImageMetadata {
  std::string media_type;  // "image/png" | "image/jpeg" | "image/gif" | "image/webp"
  int width = 0;
  int height = 0;
  int64_t bytes = 0;
};

// 解析 PNG / JPEG / GIF / WebP 文件头提取真实宽高与媒体类型（不依赖外部图像库）
std::optional<ImageMetadata> inspectImageBytes(std::span<const uint8_t> bytes) noexcept;

// 提取规范 64 位小写 SHA-256 十六进制串（兼容裸 hex 与 "sha256:<hex>"）
std::string bareAttachmentHex(std::string_view id_or_hex);
// 格式化为原版 DSH 规范附件 ID（"sha256:<64-lower-hex>"）
std::string canonicalAttachmentId(std::string_view id_or_hex);
// 净化文件附件叶文件名（对齐原版 attachment-local/file-store.ts fileLeafName）
std::string sanitizeFileLeafName(std::string_view raw_name);

// 内容寻址附件存储：$DSH_HOME/attachments/v1/objects/<sha256[0..1]>/<sha256>
class AttachmentStore {
public:
  explicit AttachmentStore(std::filesystem::path dsh_home);

  std::filesystem::path objectPath(std::string_view sha256_or_id) const;
  Result<std::string> putBytes(std::span<const uint8_t> bytes) const;
  Result<std::vector<uint8_t>> getBytes(std::string_view sha256_or_id) const;

  // 超长工具输出落盘：$DSH_HOME/spill/<id>.txt
  Result<std::filesystem::path> writeSpill(std::string_view content) const;
  // 按保留时长与总容量上限清理过期 spill 文件，防止磁盘无限增长（对齐原版 spill-local/cleanup.ts）
  size_t sweepStaleSpills(int max_age_days = 7,
                          uint64_t max_total_bytes = 128ULL * 1024ULL * 1024ULL) const;

private:
  std::filesystem::path v1_root_;
  std::filesystem::path objects_root_;
  std::filesystem::path spill_root_;
};

// Skill 与多层级指令发现器（遵循 dsh 65536 字节上限与目录覆盖优先级）
struct SkillDescriptor {
  std::string name;
  std::string description;
  std::filesystem::path skill_md_path;
  bool disable_model_invocation = false;
};

struct InstructionFile {
  std::filesystem::path path;
  std::string content;
};

std::vector<SkillDescriptor> discoverSkills(const std::filesystem::path& dsh_home,
                                            const std::optional<std::filesystem::path>& workspace_root);

std::vector<InstructionFile> discoverAgentsInstructions(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& current_dir,
    size_t max_total_bytes = 65536,
    const std::optional<std::filesystem::path>& dsh_home = std::nullopt);

}  // namespace dsh::compat
