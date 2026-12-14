#include "proto/mcp_config_importer.h"
#include "proto/mcp_config_importer_adapters.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/credential_template.h"
#include "compat/paths.h"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace dsh::proto {

namespace {

using importer_detail::FoundRawServer;
using importer_detail::ParseAdapterResult;
using importer_detail::parseClaudeCodeJsonRaw;
using importer_detail::parseCodexTomlRaw;
using importer_detail::trimAsciiWhitespace;

// 严格仅读取进程继承环境变量（绝不读取任何 .env 文件）
std::string inheritedEnvUtf8(const char* name) {
#if defined(_WIN32)
  const std::wstring wname = utf::utf8ToWide(name);
  if (const wchar_t* val = _wgetenv(wname.c_str()); val && *val) {
    return utf::wideToUtf8(val);
  }
  return {};
#else
  if (const char* val = std::getenv(name); val && *val) return std::string(val);
  return {};
#endif
}

std::filesystem::path userHomeDir() {
#if defined(_WIN32)
  const std::string up = inheritedEnvUtf8("USERPROFILE");
  if (!up.empty()) return std::filesystem::path(utf::utf8ToWide(up));
#endif
  const std::string h = inheritedEnvUtf8("HOME");
  if (!h.empty()) return std::filesystem::path(utf::utf8ToWide(h));
  return compat::resolveDshHome().parent_path();
}

std::filesystem::path resolveAbsolutePath(const std::filesystem::path& p) {
  std::error_code ec;
  auto abs_p = std::filesystem::absolute(p, ec);
  return ec ? p : abs_p.lexically_normal();
}

std::string normalizeMcpTransport(std::string_view transport) {
  const std::string t = trimAsciiWhitespace(transport);
  if (t == "http" || t == "streamable-http") return "streamable-http";
  return t;
}

// 将原始候选条目构造成白名单导入草稿，并执行条目自身合法性校验（不含撞名与项目目录检查）
std::optional<compat::McpServerDraft> buildCandidateDraft(
    const FoundRawServer& raw,
    std::optional<McpImportBlock>& out_block) {
  out_block = raw.blocked;
  if (out_block.has_value()) return std::nullopt;

  compat::McpServerDraft draft = compat::makeEmptyMcpServerDraft();
  draft.name = raw.name;
  draft.transport = (raw.transport == "stdio") ? "stdio" : "streamable-http";
  draft.auth = "none";
  if (draft.transport == "stdio") {
    draft.command = raw.command;
    draft.args = raw.args;
    draft.cwd = raw.cwd;
  } else {
    draft.url = raw.url;
  }

  // 1) 参数含空串或首尾空白阻断（防止表单保存 trim 改变命令语义）
  for (const auto& a : draft.args) {
    if (a.empty() || trimAsciiWhitespace(a) != a) {
      out_block = McpImportBlock{"entry", "args", {}};
      return std::nullopt;
    }
  }

  // 2) 模板表达式注入阻断（command / args / cwd / url 任一含 ${...}）
  bool has_tpl = compat::containsTemplateExpr(draft.command) ||
                 compat::containsTemplateExpr(draft.cwd) ||
                 compat::containsTemplateExpr(draft.url);
  for (size_t i = 0; !has_tpl && i < draft.args.size(); ++i) {
    has_tpl = compat::containsTemplateExpr(draft.args[i]);
  }
  if (has_tpl) {
    out_block = McpImportBlock{"template", {}, {}};
    return std::nullopt;
  }

  // 3) 零环复用 compat::validateMcpServerDraft 执行表单校验
  const auto problems = compat::validateMcpServerDraft(draft, {}, {});
  if (!problems.empty()) {
    McpImportBlock b;
    b.kind = "draft";
    for (const auto& p : problems) b.draft_problems.push_back(p.code);
    b.detail = b.draft_problems.front();
    out_block = std::move(b);
    return std::nullopt;
  }

  return draft;
}

// 判定候选条目是否已被现有可编辑 MCP 行完整持有（归一化同名且导入写入的 5 个核心连接字段完全一致；
// headers / env / auth_mode / disabled / tool_loading 等后续可调字段不参与判定）
bool isAlreadyHeldByExistingRow(
    const std::vector<compat::McpServerConfig>& existing_rows,
    const FoundRawServer& raw) {
  std::optional<McpImportBlock> ignored_block;
  const auto draft = buildCandidateDraft(raw, ignored_block);
  if (!draft.has_value()) return false;

  const std::string target_ref = compat::makeMcpCredentialRef(draft->name, "");
  const std::string target_transport = normalizeMcpTransport(draft->transport);
  const std::string target_url = trimAsciiWhitespace(draft->url);
  const std::string target_command = trimAsciiWhitespace(draft->command);
  const std::string target_cwd = trimAsciiWhitespace(draft->cwd);

  for (const auto& row : existing_rows) {
    if (row.uneditable) continue;
    if (compat::makeMcpCredentialRef(row.name, "") != target_ref) continue;
    if (normalizeMcpTransport(row.transport) == target_transport &&
        row.url == target_url &&
        row.command == target_command &&
        row.args == draft->args &&
        row.cwd == target_cwd) {
      return true;
    }
  }
  return false;
}

// 通用安全阻断规则评估（直接复用 compat::containsTemplateExpr 与 compat::validateMcpServerDraft）
McpImportResolvedItem evaluateRawServer(
    McpImportSource source,
    const FoundRawServer& raw,
    const std::unordered_map<std::string, std::string>& taken_holders,
    std::unordered_map<std::string, bool>& dir_exists_cache,
    bool check_project_dirs,
    std::string_view hmac_key) {
  McpImportResolvedItem res;
  auto& preview = res.preview;
  preview.source = source;
  preview.name = raw.name;
  preview.project_scope = raw.project_scope;
  preview.in_source_disabled = raw.disabled;
  preview.id = nlohmann::json::array({
      std::string(mcpImportSourceName(source)),
      raw.project_scope.empty() ? nlohmann::json(nullptr) : nlohmann::json(raw.project_scope),
      raw.name,
  }).dump();

  std::optional<McpImportBlock> block;
  std::optional<compat::McpServerDraft> draft_opt = buildCandidateDraft(raw, block);

  if (draft_opt.has_value()) {
    // 4) 与已有 MCP 行及官方保留名按 makeMcpCredentialRef(name, "") 归一化撞名检测
    const std::string norm_prefix = compat::makeMcpCredentialRef(draft_opt->name, "");
    if (auto it = taken_holders.find(norm_prefix); it != taken_holders.end()) {
      block = McpImportBlock{"name-taken", it->second, {}};
      draft_opt.reset();
    }
  }

  if (draft_opt.has_value() && check_project_dirs && draft_opt->transport == "stdio" &&
      !raw.project_scope.empty()) {
    // 5) Claude Code 本地项目 stdio 命令：校验项目目录存在且可访问
    bool ok_dir = false;
    if (auto it = dir_exists_cache.find(raw.project_scope); it != dir_exists_cache.end()) {
      ok_dir = it->second;
    } else {
      std::error_code ec;
      const std::filesystem::path dir_path(utf::utf8ToWide(raw.project_scope));
      ok_dir = std::filesystem::is_directory(compat::toNativeLongPath(dir_path), ec) && !ec;
      dir_exists_cache.emplace(raw.project_scope, ok_dir);
    }
    if (!ok_dir) {
      block = McpImportBlock{"directory", {}, {}};
      draft_opt.reset();
    }
  }

  preview.blocked = block;
  if (draft_opt.has_value()) {
    preview.transport = draft_opt->transport;
    if (draft_opt->transport == "stdio") {
      std::string cmdline = draft_opt->command;
      for (const auto& a : draft_opt->args) {
        cmdline.push_back(' ');
        cmdline.append(a);
      }
      preview.stdio_command_line = std::move(cmdline);
    }
    res.server = compat::buildMcpServerConfigFromDraft(*draft_opt, std::nullopt);
    res.draft = std::move(draft_opt);
  }

  // 计算绑定完整白名单字段（含远端 url）的防 TOCTOU HMAC-SHA256 摘要
  nlohmann::json draft_json = nullptr;
  if (res.draft.has_value()) {
    draft_json = {
        {"name", res.draft->name},
        {"transport", res.draft->transport},
        {"command", res.draft->command},
        {"args", res.draft->args},
        {"cwd", res.draft->cwd},
        {"url", res.draft->url},
    };
  }
  nlohmann::json block_json = nullptr;
  if (preview.blocked.has_value()) {
    block_json = {
        {"kind", preview.blocked->kind},
        {"detail", preview.blocked->detail},
        {"problems", preview.blocked->draft_problems},
    };
  }
  const std::string canonical_item_json = nlohmann::json::array({
      preview.id,
      std::string(mcpImportSourceName(source)),
      preview.name,
      preview.project_scope.empty() ? nlohmann::json(nullptr) : nlohmann::json(preview.project_scope),
      preview.in_source_disabled,
      std::move(draft_json),
      std::move(block_json),
  }).dump();
  preview.hmac_digest = crypto::hmacSha256Hex(hmac_key, canonical_item_json);
  return res;
}

McpImportSourceScan scanSingleSourceFile(
    McpImportSource source,
    const std::filesystem::path& path,
    const std::vector<compat::McpServerConfig>& existing_rows,
    const std::unordered_map<std::string, std::string>& taken_holders,
    std::unordered_map<std::string, bool>& dir_exists_cache,
    std::string_view hmac_key) {
  McpImportSourceScan scan;
  scan.source = source;
  scan.config_path = path;

  const auto native_path = compat::toNativeLongPath(path);
  std::error_code ec;
  const auto status = std::filesystem::status(native_path, ec);
  if (ec) {
    if (ec == std::errc::no_such_file_or_directory) {
      scan.state = McpImportFileState::Missing;
      return scan;
    }
    scan.state = McpImportFileState::UnreadableAccess;
    scan.access_error = ec.message();
    return scan;
  }
  if (!std::filesystem::exists(status)) {
    scan.state = McpImportFileState::Missing;
    return scan;
  }
  if (!std::filesystem::is_regular_file(status)) {
    scan.state = McpImportFileState::UnreadableAccess;
    scan.access_error = "Target path is not a regular file";
    return scan;
  }

  std::ifstream in(native_path, std::ios::binary);
  if (!in.is_open()) {
    scan.state = McpImportFileState::UnreadableAccess;
    scan.access_error = "Cannot open configuration file";
    return scan;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    scan.state = McpImportFileState::UnreadableAccess;
    scan.access_error = "Failed reading configuration file";
    return scan;
  }

  const ParseAdapterResult parsed = (source == McpImportSource::Codex)
                                        ? parseCodexTomlRaw(ss.str())
                                        : parseClaudeCodeJsonRaw(ss.str());
  if (!parsed.syntax_ok) {
    // 严格脱敏：绝不附带解析器原文片段（可能含明文凭据）
    scan.state = McpImportFileState::UnreadableSyntax;
    return scan;
  }

  scan.state = McpImportFileState::Read;
  scan.resolved.reserve(parsed.servers.size());
  scan.items.reserve(parsed.servers.size());
  for (const auto& raw : parsed.servers) {
    if (isAlreadyHeldByExistingRow(existing_rows, raw)) {
      ++scan.held_count;
      continue;
    }
    auto item = evaluateRawServer(source, raw, taken_holders, dir_exists_cache,
                                  /*check_project_dirs=*/true, hmac_key);
    scan.items.push_back(item.preview);
    scan.resolved.push_back(std::move(item));
  }
  return scan;
}

std::unordered_map<std::string, std::string> buildTakenHolders(
    const std::vector<compat::McpServerConfig>& existing_rows,
    const std::vector<std::string>& reserved_official_names) {
  std::unordered_map<std::string, std::string> holders;
  for (const auto& row : existing_rows) {
    const std::string key = compat::makeMcpCredentialRef(row.name, "");
    if (!holders.contains(key)) holders.emplace(key, row.name);
  }
  for (const auto& name : reserved_official_names) {
    const std::string key = compat::makeMcpCredentialRef(name, "");
    if (!holders.contains(key)) holders.emplace(key, name);
  }
  return holders;
}

}  // namespace

std::string_view mcpImportSourceName(McpImportSource source) noexcept {
  return source == McpImportSource::Codex ? "codex" : "claude-code";
}

std::filesystem::path locateExternalMcpConfig(McpImportSource source) {
  if (source == McpImportSource::Codex) {
    const std::string codex_home = trimAsciiWhitespace(inheritedEnvUtf8("CODEX_HOME"));
    if (!codex_home.empty()) {
      return resolveAbsolutePath(std::filesystem::path(utf::utf8ToWide(codex_home)) / L"config.toml");
    }
    return resolveAbsolutePath(userHomeDir() / L".codex" / L"config.toml");
  }
  const std::string claude_dir = trimAsciiWhitespace(inheritedEnvUtf8("CLAUDE_CONFIG_DIR"));
  if (!claude_dir.empty()) {
    return resolveAbsolutePath(std::filesystem::path(utf::utf8ToWide(claude_dir)) / L".claude.json");
  }
  return resolveAbsolutePath(userHomeDir() / L".claude.json");
}

McpImportAllScan discoverAllExternalMcpServers(
    const std::vector<compat::McpServerConfig>& existing_rows,
    const std::vector<std::string>& reserved_official_names,
    std::string_view hmac_key,
    const std::filesystem::path& codex_override_path,
    const std::filesystem::path& claude_override_path) {
  const auto taken_holders = buildTakenHolders(existing_rows, reserved_official_names);
  std::unordered_map<std::string, bool> dir_exists_cache;

  const std::filesystem::path codex_path =
      codex_override_path.empty() ? locateExternalMcpConfig(McpImportSource::Codex) : codex_override_path;
  const std::filesystem::path claude_path =
      claude_override_path.empty() ? locateExternalMcpConfig(McpImportSource::ClaudeCode) : claude_override_path;

  McpImportAllScan result;
  result.codex = scanSingleSourceFile(McpImportSource::Codex, codex_path, existing_rows,
                                      taken_holders, dir_exists_cache, hmac_key);
  result.claude_code = scanSingleSourceFile(McpImportSource::ClaudeCode, claude_path, existing_rows,
                                            taken_holders, dir_exists_cache, hmac_key);

  // 统计跨两来源可导入项的归一化名称频次（>= 2 标 same_name_conflict）并计算默认勾选态
  std::unordered_map<std::string, size_t> norm_counts;
  auto countScan = [&](const McpImportSourceScan& s) {
    for (const auto& item : s.items) {
      if (item.importable()) ++norm_counts[compat::makeMcpCredentialRef(item.name, "")];
    }
  };
  countScan(result.codex);
  countScan(result.claude_code);

  std::unordered_set<std::string> selected_norm_names;
  auto applyCrossSourceFlags = [&](McpImportSourceScan& s) {
    for (size_t i = 0; i < s.items.size(); ++i) {
      auto& pv = s.items[i];
      if (pv.importable()) {
        const std::string norm = compat::makeMcpCredentialRef(pv.name, "");
        pv.same_name_conflict = (norm_counts[norm] >= 2);
        if (pv.project_scope.empty() && !pv.in_source_disabled && !selected_norm_names.contains(norm)) {
          pv.default_selected = true;
          selected_norm_names.insert(norm);
        } else {
          pv.default_selected = false;
        }
      }
      if (i < s.resolved.size()) {
        s.resolved[i].preview.same_name_conflict = pv.same_name_conflict;
        s.resolved[i].preview.default_selected = pv.default_selected;
      }
    }
  };
  applyCrossSourceFlags(result.codex);
  applyCrossSourceFlags(result.claude_code);
  return result;
}

}  // namespace dsh::proto
