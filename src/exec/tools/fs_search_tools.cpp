#include "exec/tools/tool_registrars.h"

#include "base/utf.h"
#include "compat/paths.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/world/patch_applier.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_set>

namespace dsh::exec {

namespace {

std::string pickPathArg(const nlohmann::json& args) {
  if (args.contains("file_path") && args["file_path"].is_string()) return args["file_path"].get<std::string>();
  if (args.contains("path") && args["path"].is_string()) return args["path"].get<std::string>();
  return {};
}

const std::shared_ptr<agent::IExecutionWorld>& selectWorld(const agent::ToolExecutionContext& ctx,
                                                     const std::shared_ptr<agent::IExecutionWorld>& fallback) {
  return ctx.world ? ctx.world : fallback;
}

// 当文件写/改工具在沙箱提权获批后执行时，按获批目标模式构造单次放宽的本地 World（绝不收窄，也不修改会话常驻策略）
std::shared_ptr<agent::IExecutionWorld> selectEscalatedFsWorld(const std::shared_ptr<agent::IExecutionWorld>& base,
                                                               const nlohmann::json& args) {
  if (!args.is_object()) return base;
  return LocalWorld::resolveEscalated(base, args.value("sandbox_permissions", std::string{}));
}

std::string formatWithLineNumbers(std::string_view raw, int start_line) {
  if (raw.empty()) return "(empty file)";
  std::ostringstream out;
  int line_no = std::max(1, start_line);
  size_t pos = 0;
  while (pos <= raw.size()) {
    size_t nl = raw.find('\n', pos);
    const bool last = (nl == std::string_view::npos);
    std::string_view seg = last ? raw.substr(pos) : raw.substr(pos, nl - pos);
    out << std::setw(6) << line_no++ << "\t" << seg;
    if (last) break;
    out << "\n";
    pos = nl + 1;
  }
  return out.str();
}

class ReadFileTool final : public agent::ITool {
public:
  explicit ReadFileTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}
  llm::ToolSchema schema() const override {
    return {
        "read",
        "Read UTF-8 text file contents with 1-based line numbers, optional line offset, and line limit.",
        {{"type", "object"},
         {"properties", {
             {"file_path", {{"type", "string"}, {"description", "Relative or workspace path to read."}}},
             {"offset", {{"type", "integer"}, {"description", "1-based starting line number (default 1)."}}},
             {"limit", {{"type", "integer"}, {"description", "Maximum number of lines to read."}}},
         }},
         {"required", nlohmann::json::array({"file_path"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"path", {{"type", "string"}, {"description", "Canonical absolute path in the filesystem execution world."}}},
            {"offset", {{"type", "integer"}}},
            {"lines", {{"type", "array"},
                       {"items", {{"type", "object"},
                                  {"additionalProperties", false},
                                  {"properties", {
                                      {"number", {{"type", "integer"}}},
                                      {"text", {{"type", "string"}}},
                                  }},
                                  {"required", nlohmann::json::array({"number", "text"})}}}}},
            {"totalLines", {{"type", "integer"}}},
        }},
        {"required", nlohmann::json::array({"path", "offset", "lines", "totalLines"})},
    };
  }
  std::string promptGuidance() const override {
    return "Use the read tool — not shell commands like cat, sed, head, or tail — to inspect text files. "
           "Use offset and limit to read a line range or continue a large file.";
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    auto p = agent::ITool::presentCall(args, ws);
    p.kind = "read";
    p.title = "读取文件";
    return p;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const auto& w = selectWorld(ctx, world_);
    agent::FsReadRequest req;
    req.path = pickPathArg(args);
    req.start_line = std::max(1, args.value("offset", args.value("start_line", 1)));
    const int limit = args.value("limit", 0);
    req.end_line = (limit > 0) ? (req.start_line + limit - 1) : args.value("end_line", 0);
    req.session_id = ctx.session_id;
    auto r = w->readFile(req);
    if (!r) return {r.error().message, true};

    std::string formatted = formatWithLineNumbers(r.value().content, req.start_line);
    if (r.value().truncated || (req.end_line > 0 && req.end_line < r.value().total_lines)) {
      const int shown_lines = r.value().content.empty()
                                  ? 0
                                  : static_cast<int>(std::count(r.value().content.begin(), r.value().content.end(), '\n') + 1);
      const int next_offset = req.start_line + shown_lines;
      formatted.append("\n\n[Showing lines ")
          .append(std::to_string(req.start_line))
          .append("-")
          .append(std::to_string(std::max(req.start_line, next_offset - 1)))
          .append(" of ")
          .append(std::to_string(r.value().total_lines))
          .append("; pass offset=")
          .append(std::to_string(next_offset))
          .append(" to read more]");
    }
    agent::ToolResult tr;
    tr.output = std::move(formatted);
    tr.meta = nlohmann::json{{"path", r.value().resolved_path},
                             {"offset", req.start_line},
                             {"totalLines", r.value().total_lines}};
    if (ctx.for_program) {
      nlohmann::json lines_arr = nlohmann::json::array();
      const std::string_view raw = r.value().content;
      if (!raw.empty()) {
        int line_no = req.start_line;
        size_t pos = 0;
        while (pos <= raw.size()) {
          const size_t nl = raw.find('\n', pos);
          const bool last = (nl == std::string_view::npos);
          std::string_view seg = last ? raw.substr(pos) : raw.substr(pos, nl - pos);
          lines_arr.push_back({{"number", line_no++}, {"text", std::string(seg)}});
          if (last) break;
          pos = nl + 1;
        }
      }
      tr.program_value = nlohmann::json{
          {"path", r.value().resolved_path},
          {"offset", req.start_line},
          {"lines", std::move(lines_arr)},
          {"totalLines", r.value().total_lines},
      };
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

class ReadImageTool final : public agent::ITool {
public:
  explicit ReadImageTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}
  llm::ToolSchema schema() const override {
    return {
        "read_image",
        "Read a PNG/JPEG/WebP/GIF file and return the image itself. "
        "Large images are downscaled automatically; do not install image libraries or create thumbnails to inspect an image.",
        {{"type", "object"},
         {"properties", {{"file_path", {{"type", "string"}, {"description", "Path to the image file, resolved by the filesystem backend."}}}}},
         {"required", nlohmann::json::array({"file_path"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    nlohmann::json image = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"attachmentId", {{"type", "string"}}},
            {"mediaType", {{"type", "string"}, {"enum", nlohmann::json::array({"image/png", "image/jpeg", "image/webp", "image/gif"})}}},
            {"bytes", {{"type", "integer"}}},
            {"width", {{"type", "integer"}}},
            {"height", {{"type", "integer"}}},
            {"name", {{"type", "string"}}},
            {"originalDimensions", {{"type", "object"}, {"additionalProperties", false},
                                    {"properties", {{"width", {{"type", "integer"}}}, {"height", {{"type", "integer"}}}}},
                                    {"required", nlohmann::json::array({"width", "height"})}}},
        }},
        {"required", nlohmann::json::array({"attachmentId", "mediaType", "bytes", "width", "height"})},
    };
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"path", {{"type", "string"}}}, {"image", image}}},
        {"required", nlohmann::json::array({"path", "image"})},
    };
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    auto p = agent::ITool::presentCall(args, ws);
    p.kind = "read";
    const std::string fp = pickPathArg(args);
    p.title = "Read image " + fp;
    p.file_path = fp;
    return p;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string raw_path = pickPathArg(args);
    if (raw_path.find_first_not_of(" \t\r\n") == std::string::npos) {
      return {"file_path must be a non-empty string", true};
    }
    if (!ctx.attachments) {
      return {"AttachmentStore is unavailable in current execution context", true};
    }

    // 对齐原版：显式扩展名必须是受支持的图片格式；无扩展名时交由文件签名判断
    const size_t slash = raw_path.find_last_of("/\\");
    const size_t dot = raw_path.find_last_of('.');
    // Node path.extname 语义：无目录的点文件（.hidden/.png）没有扩展名
    const bool has_declared_ext = dot != std::string::npos && dot > 0 &&
                                  (slash == std::string::npos || dot > slash + 1);
    if (has_declared_ext) {
      std::string ext = raw_path.substr(dot);
      for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".webp" && ext != ".gif") {
        return {"IMAGE_UNSUPPORTED_FORMAT: cannot read \"" + raw_path + "\": the " + ext +
                    " extension does not declare a supported image format; read_image accepts PNG/JPEG/WebP/GIF files, including extension-less files in those formats",
                true};
      }
    }
    if (!ctx.model_supports_images) {
      return {"MODEL_DOES_NOT_SUPPORT_IMAGES: Current model route does not declare image input capability. "
              "Switch to a vision-capable model before calling `read_image`.",
              true};
    }
    const auto& w = selectWorld(ctx, world_);
    auto res_path = w->resolveWorldPath(raw_path, false);
    if (!res_path) return {res_path.error().message, true};

    auto raw_bytes = w->readBinaryFile(raw_path, 50u * 1024u * 1024u);
    if (!raw_bytes) {
      if (raw_bytes.error().code == "FILE_TOO_LARGE") {
        return {"IMAGE_TOO_LARGE: image exceeds the 50 MiB per-image limit: " + raw_path, true};
      }
      return {raw_bytes.error().message, true};
    }
    if (raw_bytes.value().empty()) return {"INVALID_IMAGE: Image file is empty: " + raw_path, true};
    std::vector<uint8_t> bytes(raw_bytes.value().begin(), raw_bytes.value().end());

    // 无声明扩展名时由文件签名决定类型；连签名都不受支持才是格式错误，损坏的已知格式仍报 INVALID_IMAGE
    if (!has_declared_ext) {
      auto starts = [&](size_t offset, std::string_view magic) {
        return offset + magic.size() <= bytes.size() &&
               std::memcmp(bytes.data() + offset, magic.data(), magic.size()) == 0;
      };
      const bool known_signature =
          starts(0, "\x89PNG\r\n\x1a\n") || (starts(0, "\xFF\xD8\xFF")) ||
          starts(0, "GIF87a") || starts(0, "GIF89a") ||
          (starts(0, "RIFF") && starts(8, "WEBP"));
      if (!known_signature) {
        return {"IMAGE_UNSUPPORTED_FORMAT: cannot read \"" + raw_path +
                    "\": the file signature does not declare a supported PNG/JPEG/WebP/GIF image",
                true};
      }
    }

    // 读取期完整解码、准入与规范化，确保持久附件就是模型实际看到的 8-bit 图像
    auto normalized = llm::normalizeReadImage(bytes);
    if (!normalized) {
      return {normalized.error().code + ": " + normalized.error().message + " (" + raw_path + ")", true};
    }
    // 原版在完整解码和限额检查之后才比对扩展名声明与源文件类型
    if (has_declared_ext) {
      const auto meta = compat::inspectImageBytes(bytes);
      std::string ext = raw_path.substr(dot);
      for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      const std::string declared = (ext == ".jpg" || ext == ".jpeg") ? "image/jpeg"
                                   : ext == ".png" ? "image/png"
                                   : ext == ".webp" ? "image/webp" : "image/gif";
      if (meta.has_value() && meta->width > 0 && meta->height > 0 && meta->media_type != declared) {
        return {"IMAGE_TYPE_MISMATCH: cannot read \"" + raw_path + "\": the " + ext +
                    " extension declares " + declared + " but the content is " + meta->media_type,
                true};
      }
    }
    auto stored = ctx.attachments->putBytes(normalized.value().bytes);
    if (!stored) return {"Failed to store image attachment: " + stored.error().message, true};

    const std::string resolved_u8 = res_path.value();
    if (!w->isRemote()) {
      ObservedFileTracker::shared().recordObservation(
          ctx.session_id, std::filesystem::path(utf::utf8ToWide(resolved_u8)));
    }

    agent::ToolResult tr;
    std::string envelope = "<path>" + resolved_u8 + "</path>\n<type>image</type>\n<content>\n" +
                           normalized.value().media_type + " image, " +
                           std::to_string(normalized.value().width) + "x" +
                           std::to_string(normalized.value().height) + " px, " +
                           std::to_string(normalized.value().bytes.size()) + " bytes";
    if (normalized.value().original_width > 0 && normalized.value().original_height > 0) {
      char xbuf[32]{};
      char ybuf[32]{};
      const double rx = static_cast<double>(normalized.value().original_width) / normalized.value().width;
      const double ry = static_cast<double>(normalized.value().original_height) / normalized.value().height;
      std::snprintf(xbuf, sizeof(xbuf), "%.2f", rx);
      std::snprintf(ybuf, sizeof(ybuf), "%.2f", ry);
      envelope += " (downscaled from " + std::to_string(normalized.value().original_width) + "x" +
                  std::to_string(normalized.value().original_height) + " px; ";
      if (std::string(xbuf) == std::string(ybuf)) envelope += "multiply coordinates by " + std::string(xbuf);
      else envelope += "multiply x coordinates by " + std::string(xbuf) + " and y coordinates by " + std::string(ybuf);
      envelope += " to locate features in the original file)";
    }
    envelope += "\n</content>";
    tr.output = std::move(envelope);
    const std::string canonical_id = compat::canonicalAttachmentId(stored.value());
    llm::ContentBlock img_blk;
    img_blk.type = llm::ContentBlock::Type::Image;
    img_blk.image_hash = canonical_id;
    img_blk.image_media_type = normalized.value().media_type;
    img_blk.image_width = normalized.value().width;
    img_blk.image_height = normalized.value().height;
    img_blk.file_bytes = static_cast<int64_t>(normalized.value().bytes.size());
    img_blk.file_name = utf::wideToUtf8(std::filesystem::path(utf::utf8ToWide(resolved_u8)).filename().wstring());
    img_blk.image_original_width = normalized.value().original_width;
    img_blk.image_original_height = normalized.value().original_height;
    tr.extra_blocks.push_back(img_blk);
    tr.meta = nlohmann::json{
        {"cardType", "image"},
        {"path", resolved_u8},
        {"attachmentId", canonical_id},
        {"mediaType", normalized.value().media_type},
        {"width", normalized.value().width},
        {"height", normalized.value().height},
        {"bytes", normalized.value().bytes.size()},
        {"originalWidth", normalized.value().original_width},
        {"originalHeight", normalized.value().original_height},
    };
    if (ctx.for_program) {
      nlohmann::json image = {
          {"attachmentId", canonical_id},
          {"mediaType", normalized.value().media_type},
          {"bytes", normalized.value().bytes.size()},
          {"width", normalized.value().width},
          {"height", normalized.value().height},
          {"name", img_blk.file_name},
      };
      if (normalized.value().original_width > 0 && normalized.value().original_height > 0) {
        image["originalDimensions"] = {{"width", normalized.value().original_width},
                                       {"height", normalized.value().original_height}};
      }
      tr.program_value = nlohmann::json{{"path", resolved_u8}, {"image", std::move(image)}};
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

class WriteFileTool final : public agent::ITool {
public:
  explicit WriteFileTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}
  llm::ToolSchema schema() const override {
    return {
        "write",
        "Create a new file or atomically overwrite a previously read file inside the workspace.",
        {{"type", "object"},
         {"properties",
          {{"file_path", {{"type", "string"}}},
           {"content", {{"type", "string"}}},
           {"sandbox_permissions",
            {{"type", "string"},
             {"enum", nlohmann::json::array({"workspace-write", "danger-full-access", "use_default", "require_escalated"})},
             {"description", "Narrowest wider sandbox mode for a one-shot retry after a sandbox denial; requires justification."}}},
           {"justification",
            {{"type", "string"}, {"description", "Reason shown to the user when widening sandbox_permissions."}}}}},
         {"required", nlohmann::json::array({"file_path", "content"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"path", {{"type", "string"}, {"description", "Canonical absolute path in the filesystem execution world."}}},
            {"operation", {{"type", "string"}, {"enum", nlohmann::json::array({"create", "update"})}}},
            {"before", {{"type", nlohmann::json::array({"string", "null"})}}},
            {"after", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"path", "operation", "before", "after"})},
    };
  }
  bool isMutating() const noexcept override { return true; }
  std::string promptGuidance() const override {
    return "Read an existing file before overwriting it with write and prefer edit for targeted changes.";
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    auto p = agent::ITool::presentCall(args, ws);
    p.kind = "edit";
    p.title = "写入文件";
    return p;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const auto w = selectEscalatedFsWorld(selectWorld(ctx, world_), args);
    agent::FsWriteRequest req;
    req.path = pickPathArg(args);
    req.content = args.value("content", std::string{});
    req.session_id = ctx.session_id;

    // PTC 模式下在写入前无副作用探测旧文件内容（不触发 ObservedFileTracker 观测记录）
    bool existed_before = false;
    nlohmann::json before_val = nullptr;
    if (ctx.for_program && !req.path.empty()) {
      if (auto pre_path = w->resolveWorldPath(req.path, false); pre_path) {
        if (auto st = w->statFile(*pre_path); st && st->exists && !st->is_dir) {
          existed_before = true;
          if (auto raw = w->readBinaryFile(req.path, 4u * 1024u * 1024u); raw) {
            before_val = utf::normalizePipeBytesToUtf8(*raw);
          }
        }
      }
    }

    auto r = w->writeFile(req);
    if (!r) return {r.error().message, true};
    agent::ToolResult tr{
        "Wrote " + std::to_string(req.content.size()) + " bytes to " + r.value(),
        false,
        nlohmann::json{{"operation", "write"},
                       {"path", r.value()},
                       {"diffs", nlohmann::json::array({{{"path", r.value()}, {"oldText", ""}, {"newText", req.content}}})}},
    };
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"path", r.value()},
          {"operation", existed_before ? "update" : "create"},
          {"before", std::move(before_val)},
          {"after", req.content},
      };
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

class EditFileTool final : public agent::ITool {
public:
  explicit EditFileTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}
  llm::ToolSchema schema() const override {
    return {
        "edit",
        "Replace an exact old_string snippet in an observed file with new_string (preserving CRLF/LF line endings).",
        {{"type", "object"},
         {"properties", {
             {"file_path", {{"type", "string"}}},
             {"old_string", {{"type", "string"}}},
             {"new_string", {{"type", "string"}}},
             {"replace_all", {{"type", "boolean"}}},
             {"sandbox_permissions",
              {{"type", "string"},
               {"enum", nlohmann::json::array({"workspace-write", "danger-full-access", "use_default", "require_escalated"})},
               {"description", "Narrowest wider sandbox mode for a one-shot retry after a sandbox denial; requires justification."}}},
             {"justification",
              {{"type", "string"}, {"description", "Reason shown to the user when widening sandbox_permissions."}}},
         }},
         {"required", nlohmann::json::array({"file_path", "old_string", "new_string"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"path", {{"type", "string"}, {"description", "Canonical absolute path in the filesystem execution world."}}},
            {"before", {{"type", "string"}}},
            {"after", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"path", "before", "after"})},
    };
  }
  bool isMutating() const noexcept override { return true; }
  std::string promptGuidance() const override {
    return "Read a file before editing it unless you just created or edited it in this session.";
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    auto p = agent::ITool::presentCall(args, ws);
    p.kind = "edit";
    p.title = "编辑文件";
    return p;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const auto w = selectEscalatedFsWorld(selectWorld(ctx, world_), args);
    agent::FsEditRequest req;
    req.path = pickPathArg(args);
    req.target = args.contains("old_string") && args["old_string"].is_string()
                     ? args["old_string"].get<std::string>()
                     : args.value("target", std::string{});
    req.replacement = args.contains("new_string") && args["new_string"].is_string()
                          ? args["new_string"].get<std::string>()
                          : args.value("replacement", std::string{});
    req.replace_all = args.value("replace_all", false);
    req.session_id = ctx.session_id;
    auto r = w->editFile(req);
    if (!r) return {r.error().message, true};
    nlohmann::json diff_item = {
        {"path", r.value().resolved_path},
        {"oldText", r.value().old_normalized.empty() ? req.target : r.value().old_normalized},
        {"newText", r.value().new_normalized.empty() ? req.replacement : r.value().new_normalized},
    };
    agent::ToolResult tr{
        "Edited " + r.value().resolved_path + " (" + std::to_string(r.value().replacements) + " replacement(s))\n" +
            r.value().unified_diff,
        false,
        nlohmann::json{{"path", r.value().resolved_path},
                       {"diff", r.value().unified_diff},
                       {"diffs", nlohmann::json::array({std::move(diff_item)})}},
    };
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"path", r.value().resolved_path},
          {"before", !r.value().before_text.empty() ? r.value().before_text : r.value().old_normalized},
          {"after", !r.value().after_text.empty() ? r.value().after_text : r.value().new_normalized},
      };
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

class ApplyPatchTool final : public agent::ITool {
public:
  explicit ApplyPatchTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}
  llm::ToolSchema schema() const override {
    return {
        "apply_patch",
        "Apply an atomic multi-hunk or multi-file patch (`*** Begin Patch` envelope or unified diff).",
        {{"type", "object"},
         {"properties",
          {{"input", {{"type", "string"}, {"description", "Complete patch text to apply atomically."}}},
           {"sandbox_permissions",
            {{"type", "string"},
             {"enum", nlohmann::json::array({"workspace-write", "danger-full-access", "use_default", "require_escalated"})},
             {"description", "Narrowest wider sandbox mode for a one-shot retry after a sandbox denial; requires justification."}}},
           {"justification",
            {{"type", "string"}, {"description", "Reason shown to the user when widening sandbox_permissions."}}}}},
         {"required", nlohmann::json::array({"input"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    nlohmann::json change_item = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"path", {{"type", "string"}}},
            {"before", {{"type", nlohmann::json::array({"string", "null"})}}},
            {"after", {{"type", nlohmann::json::array({"string", "null"})}}},
        }},
        {"required", nlohmann::json::array({"path", "before", "after"})},
    };
    nlohmann::json op_item = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"index", {{"type", "integer"}}},
            {"kind", {{"type", "string"}, {"enum", nlohmann::json::array({"add", "update", "delete", "move"})}}},
            {"path", {{"type", "string"}}},
            {"destination", {{"type", "string"}}},
            {"status", {{"type", "string"}, {"enum", nlohmann::json::array({"completed", "failed", "unknown", "skipped"})}}},
            {"changes", {{"type", "array"}, {"items", std::move(change_item)}}},
        }},
        {"required", nlohmann::json::array({"index", "kind", "path", "status"})},
    };
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"phase", {{"const", "commit"}}},
            {"cancelled", {{"type", "boolean"}}},
            {"operations", {{"type", "array"}, {"items", std::move(op_item)}}},
            {"affectedPaths", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        }},
        {"required", nlohmann::json::array({"phase", "cancelled", "operations", "affectedPaths"})},
    };
  }
  bool isMutating() const noexcept override { return true; }
  std::string promptGuidance() const override {
    return "Prefer apply_patch over separate edit calls for changes across files or separated regions. "
           "Give every hunk enough surrounding context lines to match one place in the current file. "
           "The whole patch is checked first (syntax, hunk matching, missing files) and a rejected patch changes "
           "nothing; once applying starts, operations run in order, stop at the first failure, and are not rolled "
           "back, so re-read affected files before retrying when needed.";
  }
  agent::ToolPresentation presentCall(const nlohmann::json&, std::string_view) const override {
    return {"edit", "应用补丁", "multi-hunk patch", {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string patch = args.value("input", args.value("patch", std::string{}));
    if (patch.empty()) return {"Missing required 'input' patch text", true};
    const auto w = selectEscalatedFsWorld(selectWorld(ctx, world_), args);
    if (w->isRemote()) {
      return {"apply_patch is only supported on local workspaces; use edit_file/write_file on SSH remotes", true};
    }
    auto res = applyMultiFilePatch(
        patch, ctx.session_id,
        [&w](std::string_view raw_path, bool for_write) { return w->resolveWorkspacePath(raw_path, for_write); });
    if (!res) return {res.error().message, true};
    agent::ToolResult tr{
        res.value().human_summary,
        false,
        nlohmann::json{{"added", res.value().added_files},
                       {"updated", res.value().updated_files},
                       {"deleted", res.value().deleted_files},
                       {"diffs", std::move(res.value().diffs)}},
    };
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"phase", "commit"},
          {"cancelled", false},
          {"operations", std::move(res.value().operations)},
          {"affectedPaths", std::move(res.value().affected_paths)},
      };
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

class GlobTool final : public agent::ITool {
public:
  explicit GlobTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}
  llm::ToolSchema schema() const override {
    return {
        "glob",
        "Find files matching a glob pattern (supports `**/`, `*`, `?`, `[a-z]`, `{a,b}`, and respects `.gitignore`), sorted by recent modification time.",
        {{"type", "object"},
         {"properties", {
             {"pattern", {{"type", "string"}, {"description", "Glob pattern such as `src/**/*.{h,cpp}`."}}},
             {"path", {{"type", "string"}, {"description", "Optional workspace subdirectory."}}},
         }},
         {"required", nlohmann::json::array({"pattern"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"root", {{"type", "string"}}},
            {"paths", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        }},
        {"required", nlohmann::json::array({"root", "paths"})},
    };
  }
  std::string promptGuidance() const override {
    return "Use the glob tool — not shell find — to discover files by path pattern.";
  }
  int64_t defaultTimeoutMs() const noexcept override { return 30'000; }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    auto p = agent::ITool::presentCall(args, ws);
    p.title = "匹配文件";
    p.subtitle = args.value("pattern", std::string{});
    return p;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const auto& w = selectWorld(ctx, world_);
    agent::SearchRequest req;
    req.pattern = args.value("pattern", std::string{});
    const bool blank_pat = std::all_of(req.pattern.begin(), req.pattern.end(),
                                       [](unsigned char c) { return std::isspace(c) != 0; });
    if (blank_pat) {
      return {"INVALID_ARGS: pattern must be a non-empty string", true};
    }
    req.sub_path = pickPathArg(args);
    req.is_glob = true;
    req.max_results = static_cast<size_t>(std::clamp(args.value("limit", 200), 1, 1000));
    auto r = w->searchFiles(req, ctx.stop);
    if (!r) return {r.error().message, true};
    std::ostringstream ss;
    for (const auto& m : r.value()) ss << m.path << "\n";
    if (r.value().empty()) ss << "(no matching files)\n";
    agent::ToolResult tr{ss.str(), false, nlohmann::json{{"count", r.value().size()}}};
    if (ctx.for_program) {
      nlohmann::json paths_arr = nlohmann::json::array();
      for (const auto& m : r.value()) paths_arr.push_back(m.path);
      tr.program_value = nlohmann::json{
          {"root", req.sub_path.empty() ? std::string{"."} : req.sub_path},
          {"paths", std::move(paths_arr)},
      };
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

class GrepTool final : public agent::ITool {
public:
  explicit GrepTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}
  llm::ToolSchema schema() const override {
    return {
        "grep",
        "Search file contents using regular expressions (respecting `.gitignore` and excluding VCS directories).",
        {{"type", "object"},
         {"properties", {
             {"pattern", {{"type", "string"}, {"description", "Regular expression to search for (ripgrep/ECMAScript syntax)."}}},
             {"path", {{"type", "string"}, {"description", "File or directory to search. Defaults to the session workspace; a relative path resolves against it."}}},
             {"include", {{"type", "string"}, {"description", "One positive glob filter for which files to search (e.g. `*.cpp`, `*.{h,cpp}`)."}}},
             {"case_insensitive", {{"type", "boolean"}, {"description", "Case-insensitive search (`-i`)."}}},
             {"context_lines", {{"type", "integer"}, {"description", "Lines of surrounding context (`-C`, 0-10)."}}},
             {"output_mode", {{"type", "string"},
                              {"enum", nlohmann::json::array({"content", "files_with_matches", "count"})}}},
         }},
         {"required", nlohmann::json::array({"pattern"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"matches", {{"type", "array"},
                         {"items", {{"type", "object"},
                                    {"additionalProperties", false},
                                    {"properties", {
                                        {"path", {{"type", "string"}}},
                                        {"lineNumber", {{"type", "integer"}}},
                                        {"line", {{"type", "string"}}},
                                    }},
                                    {"required", nlohmann::json::array({"path", "lineNumber", "line"})}}}}},
        }},
        {"required", nlohmann::json::array({"matches"})},
    };
  }
  std::string promptGuidance() const override {
    return "Use the grep tool — not shell grep or rg — to search file contents. "
           "Use read on a matched file when you need surrounding context.";
  }
  int64_t defaultTimeoutMs() const noexcept override { return 30'000; }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    auto p = agent::ITool::presentCall(args, ws);
    p.title = "搜索代码";
    p.subtitle = args.value("pattern", std::string{});
    return p;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const auto& w = selectWorld(ctx, world_);
    agent::SearchRequest req;
    req.pattern = args.value("pattern", std::string{});
    if (req.pattern.empty()) {
      return {"INVALID_ARGS: pattern must be a non-empty string", true};
    }
    req.sub_path = pickPathArg(args);
    req.file_glob = args.value("include", std::string{});
    if (!req.file_glob.empty()) {
      const bool blank_inc = std::all_of(req.file_glob.begin(), req.file_glob.end(),
                                         [](unsigned char c) { return std::isspace(c) != 0; });
      if (blank_inc) {
        return {"INVALID_ARGS: include must be a non-empty glob when given", true};
      }
      if (req.file_glob.front() == '!') {
        return {"INVALID_ARGS: include must be a positive glob filter; negated patterns (\"!...\") are not supported", true};
      }
      int brace_depth = 0;
      for (char ch : req.file_glob) {
        if (ch == '{') ++brace_depth;
        else if (ch == '}') brace_depth = std::max(0, brace_depth - 1);
        else if (ch == ',' && brace_depth == 0) {
          return {"INVALID_ARGS: include must be one glob, not a comma-separated list (use {a,b} alternation instead)", true};
        }
      }
    }
    req.context_lines = std::clamp(args.value("context_lines", 0), 0, 10);
    req.case_sensitive = !args.value("case_insensitive", false);
    req.is_glob = false;
    req.use_regex = !args.value("fixed_strings", false);
    req.max_results = static_cast<size_t>(std::clamp(args.value("head_limit", 250), 1, 1000));

    auto r = w->searchFiles(req, ctx.stop);
    if (!r) return {r.error().message, true};

    const std::string mode = args.value("output_mode", std::string{"content"});
    std::ostringstream ss;
    if (r.value().empty()) {
      ss << "(no matches)\n";
    } else if (mode == "files_with_matches") {
      std::unordered_set<std::string> seen;
      for (const auto& m : r.value()) {
        if (seen.insert(m.path).second) ss << m.path << "\n";
      }
    } else if (mode == "count") {
      std::map<std::string, int> counts;
      for (const auto& m : r.value()) ++counts[m.path];
      for (const auto& [p, c] : counts) ss << p << ":" << c << "\n";
    } else {
      for (const auto& m : r.value()) {
        ss << m.path << ":" << m.line << ": " << m.snippet << "\n";
      }
    }
    agent::ToolResult tr{ss.str(), false, nlohmann::json{{"count", r.value().size()}}};
    if (ctx.for_program) {
      nlohmann::json matches_arr = nlohmann::json::array();
      for (const auto& m : r.value()) {
        matches_arr.push_back({{"path", m.path}, {"lineNumber", m.line}, {"line", m.snippet}});
      }
      tr.program_value = nlohmann::json{{"matches", std::move(matches_arr)}};
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

}  // namespace

namespace detail {

void registerFsAndSearchTools(agent::ToolRegistry& registry,
                              std::shared_ptr<agent::IExecutionWorld> default_world) {
  registry.registerTool(std::make_shared<ReadFileTool>(default_world));
  registry.registerTool(std::make_shared<ReadImageTool>(default_world));
  registry.registerTool(std::make_shared<WriteFileTool>(default_world));
  registry.registerTool(std::make_shared<EditFileTool>(default_world));
  registry.registerTool(std::make_shared<ApplyPatchTool>(default_world));
  registry.registerTool(std::make_shared<GlobTool>(default_world));
  registry.registerTool(std::make_shared<GrepTool>(default_world));
}

}  // namespace detail

}  // namespace dsh::exec
