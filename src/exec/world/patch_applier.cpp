#include "exec/world/patch_applier.h"

#include "base/utf.h"
#include "compat/locks.h"
#include "compat/paths.h"
#include "exec/world/observed_files.h"

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace dsh::exec {

namespace {

enum class FilePatchKind : uint8_t { Update, Add, Delete };

struct PatchHunk {
  std::vector<std::pair<char, std::string>> lines;  // ' ', '-', '+'
};

struct FilePatchOp {
  FilePatchKind kind = FilePatchKind::Update;
  std::string raw_path;
  std::string move_to_raw_path;
  std::vector<PatchHunk> hunks;
  std::vector<std::string> add_lines;
};

std::vector<std::string> splitLinesNormalized(std::string_view text, bool* out_had_crlf = nullptr) {
  if (out_had_crlf) *out_had_crlf = (text.find("\r\n") != std::string_view::npos);
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) {
      std::string_view tail = text.substr(pos);
      if (!tail.empty() && tail.back() == '\r') tail.remove_suffix(1);
      lines.emplace_back(tail);
      break;
    }
    std::string_view seg = text.substr(pos, nl - pos);
    if (!seg.empty() && seg.back() == '\r') seg.remove_suffix(1);
    lines.emplace_back(seg);
    pos = nl + 1;
  }
  return lines;
}

std::string joinLinesWithEol(const std::vector<std::string>& lines, bool use_crlf, bool trailing_newline) {
  const std::string_view eol = use_crlf ? "\r\n" : "\n";
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out.append(eol);
    out.append(lines[i]);
  }
  if (trailing_newline && !lines.empty()) out.append(eol);
  return out;
}

std::string stripDiffPrefix(std::string_view header_val) {
  size_t tab = header_val.find('\t');
  if (tab != std::string_view::npos) header_val = header_val.substr(0, tab);
  while (!header_val.empty() && (header_val.front() == ' ' || header_val.front() == '"')) header_val.remove_prefix(1);
  while (!header_val.empty() && (header_val.back() == ' ' || header_val.back() == '"')) header_val.remove_suffix(1);
  if (header_val.starts_with("a/") || header_val.starts_with("b/")) {
    header_val.remove_prefix(2);
  }
  return std::string(header_val);
}

Result<std::vector<FilePatchOp>> parseStructuredEnvelopePatch(const std::vector<std::string>& lines) {
  std::vector<FilePatchOp> ops;
  size_t i = 0;
  while (i < lines.size() && !lines[i].starts_with("*** Begin Patch")) ++i;
  if (i < lines.size()) ++i;

  while (i < lines.size()) {
    const std::string& ln = lines[i];
    if (ln.starts_with("*** End Patch")) break;
    if (ln.empty()) {
      ++i;
      continue;
    }
    if (ln.starts_with("*** Add File: ")) {
      FilePatchOp op;
      op.kind = FilePatchKind::Add;
      op.raw_path = stripDiffPrefix(std::string_view(ln).substr(14));
      ++i;
      while (i < lines.size() && !lines[i].starts_with("*** ")) {
        if (lines[i].starts_with("+")) {
          op.add_lines.push_back(lines[i].substr(1));
        } else {
          op.add_lines.push_back(lines[i]);
        }
        ++i;
      }
      ops.push_back(std::move(op));
    } else if (ln.starts_with("*** Delete File: ")) {
      FilePatchOp op;
      op.kind = FilePatchKind::Delete;
      op.raw_path = stripDiffPrefix(std::string_view(ln).substr(17));
      ops.push_back(std::move(op));
      ++i;
    } else if (ln.starts_with("*** Update File: ")) {
      FilePatchOp op;
      op.kind = FilePatchKind::Update;
      op.raw_path = stripDiffPrefix(std::string_view(ln).substr(17));
      ++i;
      if (i < lines.size() && lines[i].starts_with("*** Move to: ")) {
        op.move_to_raw_path = stripDiffPrefix(std::string_view(lines[i]).substr(13));
        ++i;
      }
      PatchHunk cur_hunk;
      while (i < lines.size() && !lines[i].starts_with("*** ")) {
        const std::string& hl = lines[i];
        if (hl.starts_with("@@")) {
          if (!cur_hunk.lines.empty()) {
            op.hunks.push_back(std::move(cur_hunk));
            cur_hunk = PatchHunk{};
          }
        } else if (!hl.empty() && (hl[0] == ' ' || hl[0] == '+' || hl[0] == '-')) {
          cur_hunk.lines.emplace_back(hl[0], hl.substr(1));
        } else if (hl.empty()) {
          cur_hunk.lines.emplace_back(' ', std::string{});
        }
        ++i;
      }
      if (!cur_hunk.lines.empty()) op.hunks.push_back(std::move(cur_hunk));
      ops.push_back(std::move(op));
    } else {
      return Error::make(ErrorDomain::Tool, "INVALID_PATCH_SYNTAX",
                         "Unexpected line in patch envelope: " + ln);
    }
  }
  return ops;
}

Result<std::vector<FilePatchOp>> parseUnifiedDiffPatch(const std::vector<std::string>& lines) {
  std::vector<FilePatchOp> ops;
  size_t i = 0;
  while (i < lines.size()) {
    if (lines[i].starts_with("diff --git ") || lines[i].starts_with("index ") || lines[i].empty()) {
      ++i;
      continue;
    }
    if (lines[i].starts_with("--- ")) {
      const std::string old_hdr = stripDiffPrefix(std::string_view(lines[i]).substr(4));
      ++i;
      if (i >= lines.size() || !lines[i].starts_with("+++ ")) {
        return Error::make(ErrorDomain::Tool, "INVALID_PATCH_SYNTAX", "Missing '+++ ' header after '--- '");
      }
      const std::string new_hdr = stripDiffPrefix(std::string_view(lines[i]).substr(4));
      ++i;

      FilePatchOp op;
      if (old_hdr == "/dev/null") {
        op.kind = FilePatchKind::Add;
        op.raw_path = new_hdr;
      } else if (new_hdr == "/dev/null") {
        op.kind = FilePatchKind::Delete;
        op.raw_path = old_hdr;
      } else {
        op.kind = FilePatchKind::Update;
        op.raw_path = old_hdr;
        if (new_hdr != old_hdr) {
          op.move_to_raw_path = new_hdr;
        }
      }

      PatchHunk cur_hunk;
      while (i < lines.size() && !lines[i].starts_with("--- ") && !lines[i].starts_with("diff --git ")) {
        const std::string& hl = lines[i];
        if (hl.starts_with("@@")) {
          if (!cur_hunk.lines.empty()) {
            op.hunks.push_back(std::move(cur_hunk));
            cur_hunk = PatchHunk{};
          }
        } else if (hl.starts_with("\\ No newline")) {
          // 忽略尾部换行注解
        } else if (!hl.empty() && (hl[0] == ' ' || hl[0] == '+' || hl[0] == '-')) {
          if (op.kind == FilePatchKind::Add) {
            if (hl[0] == '+' || hl[0] == ' ') op.add_lines.push_back(hl.substr(1));
          } else {
            cur_hunk.lines.emplace_back(hl[0], hl.substr(1));
          }
        }
        ++i;
      }
      if (!cur_hunk.lines.empty()) op.hunks.push_back(std::move(cur_hunk));
      ops.push_back(std::move(op));
    } else {
      ++i;
    }
  }
  return ops;
}

Result<std::vector<std::string>> applyHunksToLines(const std::vector<std::string>& orig,
                                                   const std::vector<PatchHunk>& hunks,
                                                   std::string_view path_label) {
  std::vector<std::string> cur = orig;
  size_t search_from = 0;

  for (const auto& hunk : hunks) {
    std::vector<std::string> expected;
    std::vector<std::string> replacement;
    for (const auto& [op, txt] : hunk.lines) {
      if (op == ' ' || op == '-') expected.push_back(txt);
      if (op == ' ' || op == '+') replacement.push_back(txt);
    }

    if (expected.empty()) {
      cur.insert(cur.begin() + static_cast<std::ptrdiff_t>(search_from), replacement.begin(), replacement.end());
      search_from += replacement.size();
      continue;
    }

    size_t matched_pos = std::string::npos;
    for (size_t pos = search_from; pos + expected.size() <= cur.size(); ++pos) {
      bool ok = true;
      for (size_t k = 0; k < expected.size(); ++k) {
        if (cur[pos + k] != expected[k]) {
          ok = false;
          break;
        }
      }
      if (ok) {
        matched_pos = pos;
        break;
      }
    }

    // 回退忽略行尾多余空白二次匹配
    if (matched_pos == std::string::npos) {
      auto rtrim = [](std::string_view s) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
        return s;
      };
      for (size_t pos = search_from; pos + expected.size() <= cur.size(); ++pos) {
        bool ok = true;
        for (size_t k = 0; k < expected.size(); ++k) {
          if (rtrim(cur[pos + k]) != rtrim(expected[k])) {
            ok = false;
            break;
          }
        }
        if (ok) {
          matched_pos = pos;
          break;
        }
      }
    }

    if (matched_pos == std::string::npos) {
      return Error::make(ErrorDomain::Tool, "PATCH_HUNK_MISMATCH",
                         "Failed to locate hunk context in '" + std::string(path_label) +
                             "' starting near: " + expected.front());
    }

    cur.erase(cur.begin() + static_cast<std::ptrdiff_t>(matched_pos),
              cur.begin() + static_cast<std::ptrdiff_t>(matched_pos + expected.size()));
    cur.insert(cur.begin() + static_cast<std::ptrdiff_t>(matched_pos),
               replacement.begin(), replacement.end());
    search_from = matched_pos + replacement.size();
  }
  return cur;
}

std::string makeLocalPathKey(const std::filesystem::path& p) {
  std::wstring w = p.lexically_normal().wstring();
  for (wchar_t& ch : w) {
    if (ch == L'\\') ch = L'/';
#ifdef _WIN32
    ch = static_cast<wchar_t>(std::towlower(ch));
#endif
  }
  return utf::wideToUtf8(w);
}

PatchFileSystem::Target makeLocalTarget(const std::filesystem::path& p) {
  return PatchFileSystem::Target{utf::wideToUtf8(p.wstring()), makeLocalPathKey(p)};
}

std::filesystem::path localPathFromTarget(const PatchFileSystem::Target& target) {
  return std::filesystem::path(utf::utf8ToWide(target.display));
}

// 既有本地回调接口的适配器：本机读取/原子写/ObservedFileTracker CAS 语义保持原实现不变。
class CallbackPatchFileSystem final : public PatchFileSystem {
public:
  explicit CallbackPatchFileSystem(PatchPathResolver resolver) : resolve_(std::move(resolver)) {}

  Result<Target> resolve(std::string_view raw_path, bool for_write) override {
    auto resolved = resolve_(raw_path, for_write);
    if (!resolved) return resolved.error();
    return makeLocalTarget(resolved.value());
  }
  Result<void> verifyForWrite(std::string_view session_id, const Target& target) override {
    return ObservedFileTracker::shared().verifyForWrite(session_id, localPathFromTarget(target));
  }
  Result<void> verifyForEdit(std::string_view session_id, const Target& target) override {
    return ObservedFileTracker::shared().verifyForEdit(session_id, localPathFromTarget(target));
  }
  Result<std::optional<std::string>> readFile(const Target& target) override {
    std::ifstream in(compat::toNativeLongPath(localPathFromTarget(target)), std::ios::binary);
    if (!in.is_open()) return std::optional<std::string>{};
    std::ostringstream ss;
    ss << in.rdbuf();
    return std::optional<std::string>(ss.str());
  }
  Result<bool> exists(const Target& target) override {
    std::error_code ec;
    const bool present = std::filesystem::exists(compat::toNativeLongPath(localPathFromTarget(target)), ec);
    return !ec && present;
  }
  Result<bool> sameFile(const Target& a, const Target& b) override {
    std::error_code ec;
    const bool equivalent = std::filesystem::equivalent(
        compat::toNativeLongPath(localPathFromTarget(a)), compat::toNativeLongPath(localPathFromTarget(b)), ec);
    return !ec && equivalent;
  }
  Result<void> writeAtomic(const Target& target, std::string_view content) override {
    return compat::writeFileAtomic(localPathFromTarget(target), content, false);
  }
  Result<void> deleteFile(const Target& target) override {
    std::error_code ec;
    std::filesystem::remove(compat::toNativeLongPath(localPathFromTarget(target)), ec);
    if (ec) return Error::make(ErrorDomain::Io, "DELETE_FAILED", "Failed to delete " + target.display);
    return Result<void>::success();
  }
  Result<void> renameFile(const Target& from, const Target& to) override {
    std::error_code ec;
    std::filesystem::rename(compat::toNativeLongPath(localPathFromTarget(from)),
                            compat::toNativeLongPath(localPathFromTarget(to)), ec);
    if (ec) return Error::make(ErrorDomain::Io, "MOVE_FAILED", "Failed to rename " + from.display + " -> " + to.display);
    return Result<void>::success();
  }
  void recordObservation(std::string_view session_id, const Target& target) override {
    ObservedFileTracker::shared().recordObservation(session_id, localPathFromTarget(target));
  }
  Result<Target> adjustMoveDestination(const Target& dest, std::string_view raw_move_path) override {
    std::filesystem::path dest_path = localPathFromTarget(dest);
    // 保留用户指定的目标文件名大小写（避免 Windows weakly_canonical 将仅改大小写的文件名还原为旧磁盘名）
    const auto req_leaf = std::filesystem::path(utf::utf8ToWide(raw_move_path)).filename();
    if (!req_leaf.empty() && req_leaf != L"." && req_leaf != L".." &&
        makeLocalPathKey(dest_path.filename()) == makeLocalPathKey(req_leaf)) {
      dest_path = dest_path.parent_path() / req_leaf;
    }
    return makeLocalTarget(dest_path);
  }

private:
  PatchPathResolver resolve_;
};

}  // namespace


Result<PatchApplySummary> applyMultiFilePatch(
    std::string_view patch_text,
    std::string_view session_id,
    PatchFileSystem& file_system) {
  const auto lines = splitLinesNormalized(patch_text);
  const bool is_envelope = patch_text.find("*** Begin Patch") != std::string_view::npos ||
                           patch_text.find("*** Update File:") != std::string_view::npos ||
                           patch_text.find("*** Add File:") != std::string_view::npos ||
                           patch_text.find("*** Delete File:") != std::string_view::npos;

  auto parsed_ops = is_envelope ? parseStructuredEnvelopePatch(lines) : parseUnifiedDiffPatch(lines);
  if (!parsed_ops) return parsed_ops.error();
  if (parsed_ops.value().empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_PATCH", "Patch contained no file operations");
  }

  struct StagedCommit {
    FilePatchKind kind;
    std::string raw_path;
    PatchFileSystem::Target target;
    std::optional<PatchFileSystem::Target> move_dest;
    bool case_only_self_rename = false;
    std::string before_text;
    std::string after_text;
  };

  std::vector<StagedCommit> staged;
  staged.reserve(parsed_ops.value().size());
  std::unordered_set<std::string> seen_paths;

  // 第一阶段：全量内存预演与 CAS 校验（任一失败零写入）
  for (const auto& op : parsed_ops.value()) {
    if (op.raw_path.empty()) {
      return Error::make(ErrorDomain::Tool, "INVALID_PATCH_PATH", "Patch operation missing file path");
    }
    auto res_p = file_system.resolve(op.raw_path, true);
    if (!res_p) return res_p.error();
    const PatchFileSystem::Target target = res_p.value();
    if (!seen_paths.insert(target.key).second) {
      return Error::make(ErrorDomain::Tool, "DUPLICATE_PATCH_TARGET",
                         "Patch contains duplicate or overlapping operations for: " + op.raw_path);
    }

    if (op.kind == FilePatchKind::Add) {
      auto vw = file_system.verifyForWrite(session_id, target);
      if (!vw) return vw.error();
      const std::string after = joinLinesWithEol(op.add_lines, false, true);
      staged.push_back({FilePatchKind::Add, op.raw_path, target, std::nullopt, false, {}, after});
    } else if (op.kind == FilePatchKind::Delete) {
      auto ve = file_system.verifyForEdit(session_id, target);
      if (!ve) return ve.error();
      std::string before;
      auto content_res = file_system.readFile(target);
      if (content_res && content_res.value().has_value()) before = *content_res.value();
      staged.push_back({FilePatchKind::Delete, op.raw_path, target, std::nullopt, false, before, {}});
    } else {
      auto ve = file_system.verifyForEdit(session_id, target);
      if (!ve) return ve.error();
      std::optional<PatchFileSystem::Target> dest_target;
      bool case_only_self_rename = false;
      if (!op.move_to_raw_path.empty()) {
        auto dest_res = file_system.resolve(op.move_to_raw_path, true);
        if (!dest_res) return dest_res.error();
        auto dest_adj = file_system.adjustMoveDestination(dest_res.value(), op.move_to_raw_path);
        if (!dest_adj) return dest_adj.error();
        const PatchFileSystem::Target& dest = dest_adj.value();
        if (dest.display != target.display) {
          auto dest_exists_res = file_system.exists(dest);
          if (!dest_exists_res) return dest_exists_res.error();
          const bool dest_exists = dest_exists_res.value();
          bool same_inode = false;
          if (dest_exists) {
            auto same_res = file_system.sameFile(target, dest);
            if (!same_res) return same_res.error();
            same_inode = same_res.value();
          }
          const bool case_only = same_inode && dest.key == target.key;
          if (!case_only) {
            if (dest_exists) {
              return Error::make(ErrorDomain::Tool, "MOVE_TARGET_EXISTS",
                                 "Move destination already exists: " + op.move_to_raw_path);
            }
            if (!seen_paths.insert(dest.key).second) {
              return Error::make(ErrorDomain::Tool, "DUPLICATE_PATCH_TARGET",
                                 "Patch move destination collides with another operation: " + op.move_to_raw_path);
            }
            auto vw = file_system.verifyForWrite(session_id, dest);
            if (!vw) return vw.error();
          } else {
            case_only_self_rename = true;
          }
          dest_target = dest;
        }
      }
      auto content_res = file_system.readFile(target);
      if (!content_res) return content_res.error();
      if (!content_res.value().has_value()) {
        return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Cannot open file for patch: " + op.raw_path);
      }
      const std::string raw_before = *content_res.value();
      bool had_crlf = false;
      const bool had_trailing_nl = !raw_before.empty() && raw_before.back() == '\n';
      const auto orig_lines = splitLinesNormalized(raw_before, &had_crlf);
      auto patched_lines = applyHunksToLines(orig_lines, op.hunks, op.raw_path);
      if (!patched_lines) return patched_lines.error();
      const std::string after =
          op.hunks.empty() ? raw_before : joinLinesWithEol(patched_lines.value(), had_crlf, had_trailing_nl);
      staged.push_back({FilePatchKind::Update, op.raw_path, target, std::move(dest_target),
                         case_only_self_rename, raw_before, after});
    }
  }

  // 第二阶段：逐文件原子提交并同步更新观测指纹
  PatchApplySummary summary;
  std::ostringstream out;
  int op_index = 0;
  for (const auto& sc : staged) {
    const std::string resolved_u8 = sc.target.display;
    if (sc.kind == FilePatchKind::Delete) {
      auto rm = file_system.deleteFile(sc.target);
      if (!rm) {
        return Error::make(ErrorDomain::Io, "DELETE_FAILED", "Failed to delete " + resolved_u8);
      }
      file_system.recordObservation(session_id, sc.target);
      ++summary.deleted_files;
      out << "Deleted " << resolved_u8 << "\n";
      summary.affected_paths.push_back(resolved_u8);
      summary.operations.push_back({
          {"index", op_index++},
          {"kind", "delete"},
          {"path", resolved_u8},
          {"status", "completed"},
          {"changes", nlohmann::json::array({{{"path", resolved_u8}, {"before", sc.before_text}, {"after", nullptr}}})},
      });
      summary.diffs.push_back({
          {"path", resolved_u8},
          {"oldText", sc.before_text},
          {"newText", sc.after_text},
      });
    } else if (sc.move_dest.has_value()) {
      const PatchFileSystem::Target& dest = *sc.move_dest;
      const std::string dest_u8 = dest.display;
      if (sc.case_only_self_rename) {
        auto wr = file_system.writeAtomic(sc.target, sc.after_text);
        if (!wr) return wr.error();
        auto rn = file_system.renameFile(sc.target, dest);
        if (!rn) {
          return Error::make(ErrorDomain::Io, "MOVE_FAILED",
                             "Failed to rename " + resolved_u8 + " -> " + dest_u8);
        }
      } else {
        auto wr = file_system.writeMovedAtomic(sc.target, dest, sc.after_text);
        if (!wr) return wr.error();
        auto rm = file_system.deleteFile(sc.target);
        if (!rm) {
          return Error::make(ErrorDomain::Io, "MOVE_CLEANUP_FAILED",
                             "Moved destination written, but failed to remove source: " + resolved_u8);
        }
      }
      file_system.recordObservation(session_id, sc.target);
      file_system.recordObservation(session_id, dest);
      ++summary.updated_files;
      out << "Moved " << resolved_u8 << " -> " << dest_u8 << "\n";
      summary.affected_paths.push_back(resolved_u8);
      if (dest_u8 != resolved_u8) summary.affected_paths.push_back(dest_u8);
      summary.operations.push_back({
          {"index", op_index++},
          {"kind", "move"},
          {"path", resolved_u8},
          {"destination", dest_u8},
          {"status", "completed"},
          {"changes", nlohmann::json::array({
                          {{"path", resolved_u8}, {"before", sc.before_text}, {"after", nullptr}},
                          {{"path", dest_u8}, {"before", nullptr}, {"after", sc.after_text}},
                      })},
      });
      summary.diffs.push_back({
          {"path", dest_u8},
          {"oldPath", resolved_u8},
          {"oldText", sc.before_text},
          {"newText", sc.after_text},
      });
    } else {
      auto wr = file_system.writeAtomic(sc.target, sc.after_text);
      if (!wr) return wr.error();
      file_system.recordObservation(session_id, sc.target);
      const bool is_add = (sc.kind == FilePatchKind::Add);
      if (is_add) {
        ++summary.added_files;
        out << "Added " << resolved_u8 << "\n";
      } else {
        ++summary.updated_files;
        out << "Updated " << resolved_u8 << "\n";
      }
      summary.affected_paths.push_back(resolved_u8);
      summary.operations.push_back({
          {"index", op_index++},
          {"kind", is_add ? "add" : "update"},
          {"path", resolved_u8},
          {"status", "completed"},
          {"changes", nlohmann::json::array({
                          {{"path", resolved_u8},
                           {"before", is_add ? nlohmann::json(nullptr) : nlohmann::json(sc.before_text)},
                           {"after", sc.after_text}},
                      })},
      });
      summary.diffs.push_back({
          {"path", resolved_u8},
          {"oldText", sc.before_text},
          {"newText", sc.after_text},
      });
    }
  }
  summary.human_summary = out.str();
  return summary;
}

Result<PatchApplySummary> applyMultiFilePatch(
    std::string_view patch_text,
    std::string_view session_id,
    const PatchPathResolver& resolve_path) {
  CallbackPatchFileSystem file_system(resolve_path);
  return applyMultiFilePatch(patch_text, session_id, file_system);
}

}  // namespace dsh::exec
