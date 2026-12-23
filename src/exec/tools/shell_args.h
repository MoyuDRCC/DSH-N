#pragma once

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// Shell 工具参数的唯一纯判定：展示侧与执行侧共用，不依赖任何 UI/执行上下文。
namespace dsh::shell {

// ECMAScript WhiteSpace + LineTerminator：String.prototype.trim() 的空白集合
inline bool isJsTrimSpace(char32_t cp) noexcept {
  if (cp == 0x09 || cp == 0x0A || cp == 0x0B || cp == 0x0C || cp == 0x0D || cp == 0x20 || cp == 0xA0 ||
      cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
      cp == 0x205F || cp == 0x3000 || cp == 0xFEFF) {
    return true;
  }
  return false;
}

// UTF-8 文本按 JS trim 后是否为空；非法字节按非空白处理
inline bool isJsTrimmedEmpty(std::string_view text) noexcept {
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    char32_t cp = 0;
    size_t len = 0;
    if (c < 0x80) {
      cp = c;
      len = 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < text.size() && (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80) {
      cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3Fu);
      len = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size() &&
               (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80 &&
               (static_cast<unsigned char>(text[i + 2]) & 0xC0) == 0x80) {
      cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(text[i + 2]) & 0x3Fu);
      len = 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size() &&
               (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80 &&
               (static_cast<unsigned char>(text[i + 2]) & 0xC0) == 0x80 &&
               (static_cast<unsigned char>(text[i + 3]) & 0xC0) == 0x80) {
      cp = ((c & 0x07u) << 18) | ((static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 12) |
           ((static_cast<unsigned char>(text[i + 2]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(text[i + 3]) & 0x3Fu);
      len = 4;
    } else {
      return false;
    }
    if (!isJsTrimSpace(cp)) return false;
    i += len;
  }
  return true;
}

// 归一化并校验后的 Shell 参数（已吸收 DSH-N 的 cwd / timeout / timeout_ms 别名）
struct ParsedShellArgs {
  bool ok = false;
  std::string error;
  std::string command;
  std::optional<std::string> description;
  std::optional<std::string> workdir;
  std::optional<int64_t> timeout_ms;
  bool run_in_background = false;
};

inline bool parseTimeoutMs(const nlohmann::json& value, std::optional<int64_t>& out, std::string& error) {
  constexpr const char* kError = "Invalid 'timeoutMs' argument: expected a positive finite number";
  if (!value.is_number()) {
    error = kError;
    return false;
  }
  if (value.is_number_unsigned()) {
    const uint64_t u = value.get<uint64_t>();
    if (u == 0) {
      error = kError;
      return false;
    }
    if (u > static_cast<uint64_t>(INT64_MAX)) {
      error = "Invalid 'timeoutMs' argument: out of range";
      return false;
    }
    out = static_cast<int64_t>(u);
    return true;
  }
  if (value.is_number_integer()) {
    const int64_t v = value.get<int64_t>();
    if (v <= 0) {
      error = kError;
      return false;
    }
    out = v;
    return true;
  }
  const double d = value.get<double>();
  if (!std::isfinite(d) || d <= 0.0) {
    error = kError;
    return false;
  }
  // 毫秒按 ceil 换算；2^63 的 double 恰好为 9223372036854775808.0，等于该值即越界
  const double ceil_ms = std::ceil(d);
  if (ceil_ms >= 9223372036854775808.0) {
    error = "Invalid 'timeoutMs' argument: out of range";
    return false;
  }
  out = static_cast<int64_t>(ceil_ms);
  return true;
}

// 展示侧合法性与执行侧共用：仅校验基础 Shell 字段，提权字段由执行侧另行配对校验
inline ParsedShellArgs parseShellArgs(const nlohmann::json& args) {
  ParsedShellArgs out;
  if (!args.is_object()) {
    out.error = "Invalid shell arguments: expected an object";
    return out;
  }
  const auto cmd_it = args.find("command");
  if (cmd_it == args.end() || !cmd_it->is_string() ||
      isJsTrimmedEmpty(cmd_it->get_ref<const std::string&>())) {
    out.error = "Invalid 'command' argument: expected a non-empty string";
    return out;
  }
  out.command = cmd_it->get<std::string>();

  if (const auto it = args.find("description"); it != args.end()) {
    if (!it->is_string() || isJsTrimmedEmpty(it->get_ref<const std::string&>())) {
      out.error = "Invalid 'description' argument: expected a non-empty string";
      return out;
    }
    out.description = it->get<std::string>();
  }

  const auto wd_it = args.find("workdir");
  const auto cwd_it = args.find("cwd");
  const auto& picked_wd = (wd_it != args.end()) ? wd_it : cwd_it;
  if (picked_wd != args.end()) {
    if (!picked_wd->is_string()) {
      out.error = "Invalid 'workdir' argument: expected a string";
      return out;
    }
    out.workdir = picked_wd->get<std::string>();
  }

  for (const char* key : {"timeoutMs", "timeout", "timeout_ms"}) {
    const auto it = args.find(key);
    if (it == args.end()) continue;
    if (!parseTimeoutMs(*it, out.timeout_ms, out.error)) return out;
    break;
  }

  if (const auto it = args.find("run_in_background"); it != args.end()) {
    if (!it->is_boolean()) {
      out.error = "Invalid 'run_in_background' argument: expected a boolean";
      return out;
    }
    out.run_in_background = it->get<bool>();
  }

  out.ok = true;
  return out;
}

// 执行侧专用：配对校验 sandbox_permissions / justification，不属于展示谓词
inline std::string validateEscalationArgs(const nlohmann::json& args) {
  if (!args.is_object()) return {};
  const auto sp_it = args.find("sandbox_permissions");
  const auto jt_it = args.find("justification");
  if (sp_it != args.end() && !sp_it->is_string()) {
    return "Invalid 'sandbox_permissions' argument: expected a string";
  }
  if (jt_it != args.end() && !jt_it->is_string()) {
    return "Invalid 'justification' argument: expected a string";
  }
  if (sp_it != args.end() && jt_it == args.end()) {
    return "invalid escalation: sandbox_permissions requires a justification";
  }
  if (jt_it != args.end() && sp_it == args.end()) {
    return "invalid escalation: justification is only valid together with sandbox_permissions";
  }
  if (jt_it != args.end() && isJsTrimmedEmpty(jt_it->get_ref<const std::string&>())) {
    return "invalid justification: expected a non-empty sentence";
  }
  if (sp_it != args.end()) {
    const auto& sp = sp_it->get_ref<const std::string&>();
    if (sp != "workspace-write" && sp != "danger-full-access" && sp != "use_default" &&
        sp != "require_escalated") {
      return "Invalid 'sandbox_permissions' argument: unknown sandbox mode";
    }
  }
  return {};
}

}  // namespace dsh::shell
