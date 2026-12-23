#include "compat/cordis_mcp_patch_internal.h"

#include "compat/cordis_yaml_utils.h"
#include "compat/credentials.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::compat::cordis_mcp_detail {

std::vector<std::string> splitLines(std::string_view text) {
  std::vector<std::string> out;
  for (size_t pos = 0; pos < text.size();) {
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) end = text.size();
    std::string ln(text.substr(pos, end - pos));
    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
    out.push_back(std::move(ln));
    pos = end + 1;
  }
  return out;
}

void splitPreservedYaml(const std::vector<std::string>& preserved,
                        std::vector<std::string>& out_oauth_children,
                        std::vector<std::string>& out_other_lines) {
  bool in_oauth = false;
  for (const auto& ln : preserved) {
    const int ind = yaml::leadingSpaces(ln);
    const std::string t = yaml::trim(ln);
    if (ind == 0 && !t.empty()) {
      in_oauth = (t == "oauth:");
      if (in_oauth) continue;
      std::string k, v;
      if (yaml::splitKeyValue(t, k, v) && k == "enabled") continue;
      out_other_lines.push_back(ln);
    } else if (in_oauth) {
      out_oauth_children.push_back(ln);
    } else {
      out_other_lines.push_back(ln);
    }
  }
}

void appendMcpConfigYaml(std::vector<std::string>& out, int ci, const McpServerConfig& s) {
  std::string wire = s.transport.empty() ? (s.command.empty() ? "streamable-http" : "stdio") : s.transport;
  if (wire == "http") wire = "streamable-http";

  std::vector<std::string> oauth_extra;
  std::vector<std::string> other_preserved;
  splitPreservedYaml(s.preserved_yaml_lines, oauth_extra, other_preserved);

  const std::string pad = yaml::indentStr(ci);
  const std::string sub = yaml::indentStr(ci + 2);
  out.push_back(pad + "serverName: " + yaml::formatScalar(s.name));
  out.push_back(pad + "transport: " + yaml::formatScalar(wire));
  if (wire == "stdio") {
    if (!s.command.empty()) out.push_back(pad + "command: " + yaml::formatScalar(s.command));
    if (!s.args.empty()) {
      out.push_back(pad + "args:");
      for (const auto& a : s.args) out.push_back(sub + "- " + yaml::formatScalar(a));
    }
    if (!s.cwd.empty()) out.push_back(pad + "cwd: " + yaml::formatScalar(s.cwd));
    if (!s.env.empty()) {
      out.push_back(pad + "env:");
      for (const auto& [ek, ev] : s.env) {
        if (!ek.empty()) out.push_back(sub + yaml::formatKey(ek) + ": " + yaml::formatScalar(ev));
      }
    }
  } else {
    if (!s.url.empty()) out.push_back(pad + "url: " + yaml::formatScalar(s.url));
    if (!s.headers.empty()) {
      out.push_back(pad + "headers:");
      for (const auto& [hk, hv] : s.headers) {
        if (!hk.empty()) out.push_back(sub + yaml::formatKey(hk) + ": " + yaml::formatScalar(hv));
      }
    }
    if (s.auth_mode == "oauth") {
      const std::string cred_key =
          !s.oauth_credential_key.empty()
              ? s.oauth_credential_key
              : ("mcp-client/" + CredentialStore::normalizeCredentialKeySegment(s.name));
      out.push_back(pad + "oauth:");
      out.push_back(sub + "credentialKey: " + yaml::formatScalar(cred_key));
      if (!s.oauth_client_id.empty()) out.push_back(sub + "clientId: " + yaml::formatScalar(s.oauth_client_id));
      if (!s.oauth_scopes.empty()) {
        std::string joined;
        for (size_t i = 0; i < s.oauth_scopes.size(); ++i) {
          if (i > 0) joined.push_back(' ');
          joined.append(s.oauth_scopes[i]);
        }
        out.push_back(sub + "scope: " + yaml::formatScalar(joined));
      }
      yaml::reindentAppend(out, oauth_extra, ci);
    }
  }

  if (!s.tool_loading.empty() && s.tool_loading != "eager") {
    out.push_back(pad + "toolLoading: " + yaml::formatScalar(s.tool_loading));
  }
  if (s.tool_call_timeout_ms > 0 && s.tool_call_timeout_ms != 60'000) {
    out.push_back(pad + "toolCallTimeoutMs: " + std::to_string(s.tool_call_timeout_ms));
  }
  if (!other_preserved.empty()) yaml::reindentAppend(out, other_preserved, ci);
}

void appendMcpInsertEntry(std::vector<std::string>& out, int entry_indent, const McpServerConfig& s) {
  if (s.uneditable && !s.raw_uneditable_block.empty()) {
    const auto raw_lines = splitLines(s.raw_uneditable_block);
    const int src_ind = raw_lines.empty() ? entry_indent : yaml::leadingSpaces(raw_lines.front());
    yaml::reindentAppend(out, raw_lines, entry_indent - src_ind);
    return;
  }
  const std::string row_id = s.cordis_row_id.empty() ? ("mcp-server-" + s.name) : s.cordis_row_id;
  const std::string mod = s.cordis_module_name.empty() ? std::string(kDefaultMcpRowModule) : s.cordis_module_name;
  out.push_back(yaml::indentStr(entry_indent) + "- id: " + yaml::formatScalar(row_id));
  out.push_back(yaml::indentStr(entry_indent + 2) + "name: " + yaml::formatScalar(mod));
  if (s.disabled) out.push_back(yaml::indentStr(entry_indent + 2) + "disabled: true");
  out.push_back(yaml::indentStr(entry_indent + 2) + "config:");
  appendMcpConfigYaml(out, entry_indent + 4, s);
}

void appendInheritedOverrideSection(std::vector<std::string>& out,
                                    const McpServerConfig& row,
                                    bool emit_disabled,
                                    bool emit_config) {
  const std::string mod = row.cordis_module_name.empty() ? std::string(kDefaultMcpRowModule) : row.cordis_module_name;
  out.push_back("- id: " + yaml::formatScalar(row.cordis_row_id));
  if (emit_config) out.push_back("  name: " + yaml::formatScalar(mod));
  if (emit_disabled) out.push_back(std::string("  disabled: ") + (row.disabled ? "true" : "false"));
  if (emit_config) {
    out.push_back("  config:");
    appendMcpConfigYaml(out, 4, row);
  }
}

// 原位保留顶层 override 的 config: 子块与注释，仅更新或移除其顶层 disabled: 字段
void emitOverrideWithUpdatedDisabled(std::vector<std::string>& out,
                                     const std::vector<std::string>& lines,
                                     size_t begin,
                                     size_t clean_end,
                                     size_t range_end,
                                     bool want_disabled,
                                     bool emit_disabled_line) {
  const std::string val_str = want_disabled ? "true" : "false";
  bool handled = false;
  for (size_t k = begin; k < clean_end; ++k) {
    if (k == begin) {
      const std::string first_t = yaml::trim(lines[k]);
      std::string fk, fv;
      if (first_t.starts_with("- ") &&
          yaml::splitKeyValue(yaml::trim(std::string_view(first_t).substr(2)), fk, fv) && fk == "disabled") {
        out.push_back("- disabled: " + val_str);
        handled = true;
      } else {
        out.push_back(lines[k]);
      }
      continue;
    }
    const std::string t = yaml::trim(lines[k]);
    if (!t.empty() && t.front() != '#' && yaml::leadingSpaces(lines[k]) == 2 && !t.starts_with("- ")) {
      std::string fk, fv;
      if (yaml::splitKeyValue(t, fk, fv)) {
        if (fk == "disabled") {
          if (emit_disabled_line && !handled) out.push_back("  disabled: " + val_str);
          handled = true;
          continue;
        }
        if (fk == "config" && emit_disabled_line && !handled) {
          out.push_back("  disabled: " + val_str);
          handled = true;
        }
      }
    }
    out.push_back(lines[k]);
  }
  if (emit_disabled_line && !handled) {
    out.push_back("  disabled: " + val_str);
  }
  for (size_t k = clean_end; k < range_end; ++k) out.push_back(lines[k]);
}

}  // namespace dsh::compat::cordis_mcp_detail
