#pragma once

#include "exec/tools/shell_args.h"

#include <nlohmann/json.hpp>

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// 顶层工具卡与 PTC 子调用共用的 Shell 终端卡纯判定。
// 输入全部显式给出：name、完整解析后的 args（args_complete=false 表示预览已截断，不得重新解析）、
// settled、isError、background、meta 与完整原始 output。
namespace dsh::ui {

inline bool metaBool(const nlohmann::json* meta, const char* key) {
  if (!meta || !meta->is_object()) return false;
  const auto it = meta->find(key);
  return it != meta->end() && it->is_boolean() && it->get<bool>();
}

inline bool isPromotedShellMeta(const nlohmann::json& meta) {
  if (!meta.is_object()) return false;
  const auto it = meta.find("kind");
  return it != meta.end() && it->is_string() && it->get_ref<const std::string&>() == "promoted";
}

inline bool isPersistentShellMeta(const nlohmann::json* meta) {
  if (!meta || !meta->is_object()) return false;
  const auto it = meta->find("kind");
  return it != meta->end() && it->is_string() && it->get_ref<const std::string&>() == "persistent";
}

// 记录的工作区路径可能来自 Windows 本地或 Linux/macOS 远端，不能依赖宿主平台的 path::is_absolute
inline bool isAbsoluteRecordedPath(std::string_view raw) {
  if (raw.empty()) return false;
  if (raw.front() == '/' || raw.front() == '\\') return true;
  return raw.size() >= 3 && ((raw[0] >= 'A' && raw[0] <= 'Z') || (raw[0] >= 'a' && raw[0] <= 'z')) &&
         raw[1] == ':' && (raw[2] == '/' || raw[2] == '\\');
}

// 结果 meta 记录的 bash/pwsh 一次性调用绝对 cwd；持久 Shell 也记录 cwd，因此排除 kind=persistent
inline bool isSettledOneShotShellMeta(const nlohmann::json* meta) {
  if (!meta || !meta->is_object()) return false;
  const auto cwd_it = meta->find("cwd");
  if (cwd_it == meta->end() || !cwd_it->is_string() || cwd_it->get_ref<const std::string&>().empty()) return false;
  if (!isAbsoluteRecordedPath(cwd_it->get_ref<const std::string&>())) return false;
  return !isPersistentShellMeta(meta);
}

inline bool hasPromotedShellMarker(std::string_view output) {
  // 标记必须位于输出最末（末尾带换行不算）
  if (const size_t nl = output.rfind('\n'); nl != std::string_view::npos) output.remove_prefix(nl + 1);
  constexpr std::string_view kPrefix = "[still running after ";
  constexpr std::string_view kMiddle = "ms; moved to background job ";
  if (!output.starts_with(kPrefix) || !output.ends_with(']')) return false;
  output.remove_prefix(kPrefix.size());
  output.remove_suffix(1);
  const size_t sep = output.find(kMiddle);
  if (sep == std::string_view::npos || sep == 0) return false;
  if (output.substr(0, sep).find(';') != std::string_view::npos) return false;
  const std::string_view job = output.substr(sep + kMiddle.size());
  return !job.empty() && job.find(']') == std::string_view::npos;
}

// —— 上游 spill-policy notice：末尾完整 '(Omitted … / More bytes were omitted. … Full formatted result stored at: … . …)' ——
constexpr std::string_view kUpstreamLocation = " Full formatted result stored at: ";
constexpr std::string_view kUpstreamGuidance = ". ";
constexpr uint64_t kJsSafeIntegerMax = 9007199254740991ULL;

inline bool isCanonicalNoticeCount(std::string_view digits, uint64_t max) {
  if (digits.empty()) return false;
  if (digits.size() > 1 && digits.front() == '0') return false;
  for (const char c : digits) {
    if (c < '0' || c > '9') return false;
  }
  uint64_t value = 0;
  for (const char c : digits) {
    if (value > (max - static_cast<uint64_t>(c - '0')) / 10) return false;
    value = value * 10 + static_cast<uint64_t>(c - '0');
  }
  return true;
}

inline bool isUpstreamOmission(std::string_view text) {
  // 先剥离可选的整图遗漏：" Omitted N images."（N 为 [1-9][0-9]* 且不超过 JS 安全整数）
  constexpr std::string_view kImagesSuffix = " images.";
  constexpr std::string_view kImagesPrefix = " Omitted ";
  if (text.ends_with(kImagesSuffix)) {
    const size_t digits_end = text.size() - kImagesSuffix.size();
    size_t digits_begin = digits_end;
    while (digits_begin > 0 && text[digits_begin - 1] >= '0' && text[digits_begin - 1] <= '9') --digits_begin;
    if (digits_begin == digits_end || text[digits_begin] == '0') return false;
    if (digits_begin < kImagesPrefix.size() ||
        text.substr(digits_begin - kImagesPrefix.size(), kImagesPrefix.size()) != kImagesPrefix) return false;
    if (!isCanonicalNoticeCount(text.substr(digits_begin, digits_end - digits_begin), kJsSafeIntegerMax)) return false;
    text.remove_suffix(text.size() - (digits_begin - kImagesPrefix.size()));
  }
  if (text.empty() || text == "More bytes were omitted." || text == "Omitted 0 bytes.") return true;
  constexpr std::string_view kOmitted = "Omitted ";
  constexpr std::string_view kBytes = " bytes.";
  if (!text.starts_with(kOmitted) || !text.ends_with(kBytes)) return false;
  const std::string_view digits = text.substr(kOmitted.size(), text.size() - kOmitted.size() - kBytes.size());
  return isCanonicalNoticeCount(digits, kJsSafeIntegerMax);
}

// 识别持久化文本末尾的完整上游 spill notice（只认文本约定，不宣称来源可信）
inline bool hasUpstreamSpillNotice(std::string_view text) {
  if (!text.ends_with(')')) return false;
  size_t start = 0;
  while (true) {
    const size_t next = text.find("\n\n(", start);
    const size_t candidate_end = next == std::string_view::npos ? text.size() - 1 : next;
    if (candidate_end > start) {
      const std::string_view candidate = text.substr(start, candidate_end - start);
      const size_t location = candidate.find(kUpstreamLocation, 1);
      if (candidate.starts_with('(') && location != std::string_view::npos &&
          isUpstreamOmission(candidate.substr(1, location - 1))) {
        return text.find(kUpstreamGuidance, start + location + kUpstreamLocation.size()) != std::string_view::npos;
      }
    }
    if (next == std::string_view::npos) return false;
    start = next + 2;  // 指向分隔符后的 '('
  }
}

// —— DSH-N applySpillPolicy：\n\n...[Output spilled to disk: <path> (total N bytes, M characters omitted). Use `read` ...]\n
// 之后仅允许换行或 \n--- Tail preview ---\n<tail>；无 tail 时以 \n 结束；spill 写入失败以固定结尾结尾 ——
inline bool isNativeSpillSuffixOk(std::string_view suffix) {
  size_t i = 0;
  while (i < suffix.size() && suffix[i] == '\n') ++i;
  if (i == suffix.size()) return true;
  return suffix.substr(i).starts_with("--- Tail preview ---\n");
}

inline bool hasNativeSpillNotice(std::string_view text) {
  // 生产者以 \n\n 开头追加；单独一条 notice 也按约定识别（与上游 hasSpillNotice 的 notice-only 一致）
  constexpr std::string_view kMarker = "...[Output spilled to disk: ";
  constexpr std::string_view kTotal = " (total ";
  constexpr std::string_view kBytesSep = " bytes, ";
  constexpr std::string_view kCharsSep = " characters omitted). Use `read` with `offset` and `limit` to inspect full output.]";
  size_t pos = 0;
  while ((pos = text.find(kMarker, pos)) != std::string_view::npos) {
    const bool at_boundary = pos == 0 || (pos >= 2 && text[pos - 1] == '\n' && text[pos - 2] == '\n');
    if (!at_boundary) {
      pos += kMarker.size();
      continue;
    }
    std::string_view rest = text.substr(pos + kMarker.size());
    const size_t total = rest.find(kTotal);
    if (total != std::string_view::npos && total > 0) {
      const std::string_view after_total = rest.substr(total + kTotal.size());
      const size_t bytes_sep = after_total.find(kBytesSep);
      if (bytes_sep != std::string_view::npos && isCanonicalNoticeCount(after_total.substr(0, bytes_sep), UINT64_MAX)) {
        const std::string_view after_bytes = after_total.substr(bytes_sep + kBytesSep.size());
        const size_t chars_sep = after_bytes.find(kCharsSep);
        if (chars_sep != std::string_view::npos &&
            isCanonicalNoticeCount(after_bytes.substr(0, chars_sep), UINT64_MAX)) {
          const size_t after_notice = pos + kMarker.size() + total + kTotal.size() + bytes_sep + kBytesSep.size() +
                                     chars_sep + kCharsSep.size();
          if (isNativeSpillSuffixOk(text.substr(after_notice))) return true;
        }
      }
    }
    pos += kMarker.size();
  }
  return false;
}

inline bool hasNativeSpillWriteFailed(std::string_view text) {
  // 生产者固定输出 head + 换行 + notice，缺少换行的普通输出不得误判
  return text.ends_with("\n...[output truncated; spill write failed]");
}

inline bool isShellTruncatedNoticeAtEnd(std::string_view text) {
  constexpr std::string_view kPlain = "[output truncated]";
  constexpr std::string_view kFull = "[output truncated; full output: ";
  constexpr std::string_view kCapped = "[output truncated; spilled first 64 MiB (truncated) to: ";
  if (text.ends_with(kPlain)) {
    const std::string_view before = text.substr(0, text.size() - kPlain.size());
    if (before.empty() || before.back() == '\n') return true;
  }
  if (text.size() < 2 || text.back() != ']') return false;
  for (const std::string_view prefix : {kFull, kCapped}) {
    const size_t pos = text.rfind(prefix);
    if (pos == std::string_view::npos || text.size() <= pos + prefix.size() + 1) continue;
    if (pos > 0 && text[pos - 1] != '\n') continue;
    const std::string_view path = text.substr(pos + prefix.size(), text.size() - pos - prefix.size() - 1);
    if (!path.empty() && path.find('\n') == std::string_view::npos) return true;
  }
  return false;
}

// Shell 输出截断提示固定在 stdout/stderr 段落末尾；其后可跟 [stderr] 段或最终退出标记
inline bool hasShellOutputTruncatedNotice(std::string_view text) {
  if (text.ends_with(']')) {
    const size_t nl = text.rfind('\n');
    if (nl != std::string_view::npos) {
      const std::string_view tail_line = text.substr(nl);
      const bool exit_marker = tail_line.starts_with("\n[exit code: ") || tail_line.starts_with("\n[killed by signal: ");
      if (exit_marker && tail_line.back() == ']') {
        const size_t inner_end = tail_line.find(']', 1);
        if (inner_end == tail_line.size() - 1) text.remove_suffix(tail_line.size());
      }
    }
  }
  if (isShellTruncatedNoticeAtEnd(text)) return true;
  constexpr std::string_view kStderr = "\n[stderr]\n";
  if (const size_t sep = text.rfind(kStderr); sep != std::string_view::npos) {
    if (isShellTruncatedNoticeAtEnd(text.substr(0, sep))) return true;
    if (isShellTruncatedNoticeAtEnd(text.substr(sep + kStderr.size()))) return true;
  }
  return false;
}

// —— 退出状态：只从完整原始 output 的最末标记行，或 result meta 读取 ——
struct ShellExitStatus {
  bool has_exit_code = false;
  int exit_code = 0;
  bool null_exit_code = false;
  std::string signal;
};

inline ShellExitStatus parseShellExitAtEnd(std::string_view output) {
  ShellExitStatus s;
  if (output.empty() || output.back() != ']') return s;
  const size_t nl = output.rfind('\n');
  if (nl == std::string_view::npos) return s;
  const std::string_view line = output.substr(nl + 1);
  constexpr std::string_view kSignalPrefix = "[killed by signal: ";
  if (line.starts_with(kSignalPrefix) && line.size() > kSignalPrefix.size() + 1) {
    const std::string_view signal = line.substr(kSignalPrefix.size(), line.size() - kSignalPrefix.size() - 1);
    if (!signal.empty() && signal.find(']') == std::string_view::npos) {
      s.signal = std::string(signal);
      return s;
    }
  }
  constexpr std::string_view kExitPrefix = "[exit code: ";
  if (!line.starts_with(kExitPrefix) || line.size() <= kExitPrefix.size() + 1) return s;
  const std::string_view value = line.substr(kExitPrefix.size(), line.size() - kExitPrefix.size() - 1);
  if (value == "null") {
    s.null_exit_code = true;
    return s;
  }
  int parsed = 0;
  const auto res = std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (res.ec == std::errc{} && res.ptr == value.data() + value.size()) {
    s.exit_code = parsed;
    s.has_exit_code = true;
  }
  return s;
}

inline ShellExitStatus resolveShellExitStatus(std::string_view output, const nlohmann::json* meta) {
  ShellExitStatus s;
  if (meta && meta->is_object()) {
    const auto sig = meta->find("signal");
    if (sig != meta->end() && sig->is_string() && !sig->get_ref<const std::string&>().empty()) {
      s.signal = sig->get<std::string>();
      return s;
    }
  }
  ShellExitStatus tail = parseShellExitAtEnd(output);
  if (!tail.signal.empty()) {
    s.signal = std::move(tail.signal);
    return s;
  }
  if (meta && meta->is_object()) {
    const auto code = meta->find("exitCode");
    if (code != meta->end()) {
      if (code->is_number_integer()) {
        s.exit_code = code->get<int>();
        s.has_exit_code = true;
        return s;
      }
      if (code->is_null()) {
        s.null_exit_code = true;
        return s;
      }
    }
    const auto alt = meta->find("exit_code");
    if (alt != meta->end() && alt->is_number_integer()) {
      s.exit_code = alt->get<int>();
      s.has_exit_code = true;
      return s;
    }
  }
  return tail;
}

enum class ShellToolShape { None, Core, Legacy };

// 上游一次性终端只认 bash / pwsh；其余为 DSH-N 历史别名，仅显式 description 时保留终端语义
inline ShellToolShape shellToolShape(std::string_view name) {
  if (name == "bash" || name == "pwsh") return ShellToolShape::Core;
  if (name == "powershell" || name == "run_shell" || name == "run_command") return ShellToolShape::Legacy;
  return ShellToolShape::None;
}

struct ShellCardInput {
  std::string_view name;
  const nlohmann::json* args = nullptr;
  bool args_complete = true;
  bool settled = false;
  bool is_error = false;
  bool background = false;
  const nlohmann::json* meta = nullptr;
  std::string_view output;
  // args_complete=false（args 预览已截断）时沿用投影阶段按完整参数得到的事实，不重新解析 args
  bool previous_terminal = false;
  bool description_omitted = false;
};

struct ShellCardDecision {
  bool terminal = false;
  bool background = false;
  bool running = false;
  bool statusless = false;
  ShellExitStatus exit;
};

inline ShellCardDecision classifyShellCard(const ShellCardInput& in) {
  ShellCardDecision d;
  const ShellToolShape shape = shellToolShape(in.name);
  if (shape == ShellToolShape::None) return d;
  const bool args_known = in.args_complete && in.args != nullptr;
  dsh::shell::ParsedShellArgs parsed;
  if (args_known) {
    parsed = dsh::shell::parseShellArgs(*in.args);
    if (!parsed.ok) return d;
  } else if (!in.previous_terminal) {
    // args 预览被截断：只有投影阶段用完整参数已判 Bash 才可保留；其余仍为 Generic
    return d;
  }
  // 别名省略 description 在参数完整时直接拒绝；截断时沿用投影阶段结论
  if (shape == ShellToolShape::Legacy && args_known && !parsed.description.has_value()) return d;
  bool background = in.background;
  if (args_known) background = background || parsed.run_in_background;
  background = background || metaBool(in.meta, "background") || metaBool(in.meta, "runInBackground");
  d.background = background;
  // 未结算的合法 shell 保留运行中的终端卡
  if (!in.settled) {
    d.terminal = true;
    d.running = true;
    return d;
  }
  // isError 先于后台、promoted 与退出码判定
  if (in.is_error) return d;
  // 主动后台调用即使带 promoted 标记/元数据或 spill 也保留后台终端状态
  if (background) {
    d.terminal = true;
    return d;
  }
  if (isPersistentShellMeta(in.meta)) return d;
  if ((in.meta && isPromotedShellMeta(*in.meta)) || hasPromotedShellMarker(in.output)) {
    d.statusless = true;
    return d;
  }
  if (hasUpstreamSpillNotice(in.output) || hasNativeSpillNotice(in.output) ||
      hasNativeSpillWriteFailed(in.output) || hasShellOutputTruncatedNotice(in.output)) {
    d.statusless = true;
    return d;
  }
  const bool omitted = args_known ? !parsed.description.has_value() : in.description_omitted;
  if (shape == ShellToolShape::Core && omitted && !isSettledOneShotShellMeta(in.meta)) return d;
  d.terminal = true;
  d.exit = resolveShellExitStatus(in.output, in.meta);
  return d;
}

}  // namespace dsh::ui
