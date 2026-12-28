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
using importer_detail::parseAntigravityJsonRaw;
using importer_detail::parseClaudeCodeJsonRaw;
using importer_detail::parseCodexTomlRaw;
using importer_detail::parseKimiCodeJsonRaw;
using importer_detail::parseZCodeJsonRaw;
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
  const std::string up = trimAsciiWhitespace(inheritedEnvUtf8("USERPROFILE"));
  if (!up.empty()) return std::filesystem::path(utf::utf8ToWide(up));
#endif
  const std::string h = trimAsciiWhitespace(inheritedEnvUtf8("HOME"));
  if (!h.empty()) return std::filesystem::path(utf::utf8ToWide(h));
  return compat::resolveDshHome().parent_path();
}

// 先取 HOME，再取 USERPROFILE，均缺省时回退用户主目录
std::filesystem::path envUserHome() {
  const std::string env_home = trimAsciiWhitespace(inheritedEnvUtf8("HOME"));
  if (!env_home.empty()) return std::filesystem::path(utf::utf8ToWide(env_home));
  const std::string env_up = trimAsciiWhitespace(inheritedEnvUtf8("USERPROFILE"));
  if (!env_up.empty()) return std::filesystem::path(utf::utf8ToWide(env_up));
  return userHomeDir();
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

// 判定候选草稿是否已被现有可编辑 MCP 行完整持有（归一化同名且导入写入的 5 个核心连接字段完全一致；
// headers / env / auth_mode / disabled / tool_loading 等后续可调字段不参与判定）
bool isAlreadyHeldByExistingRow(
    const std::vector<compat::McpServerConfig>& existing_rows,
    const compat::McpServerDraft& draft) {
  const std::string target_ref = compat::makeMcpCredentialRef(draft.name, "");
  const std::string target_transport = normalizeMcpTransport(draft.transport);
  const std::string target_url = trimAsciiWhitespace(draft.url);
  const std::string target_command = trimAsciiWhitespace(draft.command);
  const std::string target_cwd = trimAsciiWhitespace(draft.cwd);

  for (const auto& row : existing_rows) {
    if (row.uneditable) continue;
    if (compat::makeMcpCredentialRef(row.name, "") != target_ref) continue;
    if (normalizeMcpTransport(row.transport) == target_transport &&
        row.url == target_url &&
        row.command == target_command &&
        row.args == draft.args &&
        row.cwd == target_cwd) {
      return true;
    }
  }
  return false;
}

// 通用安全阻断规则评估（直接复用已构造的单次草稿与前置阻断，避免对每条服务重复校验两遍）
McpImportResolvedItem evaluateRawServer(
    McpImportSource source,
    const FoundRawServer& raw,
    std::optional<compat::McpServerDraft> draft_opt,
    std::optional<McpImportBlock> block,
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
  // 防御异常超大配置文件（如含海量历史缓存的 ~/.claude.json）导致内存尖峰
  constexpr uintmax_t kMaxExternalConfigBytes = 32u * 1024u * 1024u;
  const uintmax_t file_sz = std::filesystem::file_size(native_path, ec);
  if (!ec && file_sz > kMaxExternalConfigBytes) {
    scan.state = McpImportFileState::UnreadableAccess;
    scan.access_error = "Configuration file exceeds 32 MB limit";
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

  const std::string raw_text = ss.str();
  ParseAdapterResult parsed;
  switch (source) {
    case McpImportSource::Codex: parsed = parseCodexTomlRaw(raw_text); break;
    case McpImportSource::ClaudeCode: parsed = parseClaudeCodeJsonRaw(raw_text); break;
    case McpImportSource::KimiCode: parsed = parseKimiCodeJsonRaw(raw_text); break;
    case McpImportSource::ZCode: parsed = parseZCodeJsonRaw(raw_text); break;
    case McpImportSource::Antigravity: parsed = parseAntigravityJsonRaw(raw_text); break;
  }
  if (!parsed.syntax_ok) {
    // 严格脱敏：绝不附带解析器原文片段（可能含明文凭据）
    scan.state = McpImportFileState::UnreadableSyntax;
    return scan;
  }

  scan.state = McpImportFileState::Read;
  scan.resolved.reserve(parsed.servers.size());
  scan.items.reserve(parsed.servers.size());
  for (const auto& raw : parsed.servers) {
    std::optional<McpImportBlock> draft_block;
    auto draft_opt = buildCandidateDraft(raw, draft_block);
    if (draft_opt.has_value() && isAlreadyHeldByExistingRow(existing_rows, *draft_opt)) {
      ++scan.held_count;
      continue;
    }
    auto item = evaluateRawServer(source, raw, std::move(draft_opt), std::move(draft_block),
                                  taken_holders, dir_exists_cache,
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
  switch (source) {
    case McpImportSource::Codex: return "codex";
    case McpImportSource::ClaudeCode: return "claude-code";
    case McpImportSource::KimiCode: return "kimi-code";
    case McpImportSource::ZCode: return "zcode";
    case McpImportSource::Antigravity: return "antigravity";
  }
  return "codex";
}

std::filesystem::path locateExternalMcpConfig(McpImportSource source) {
  switch (source) {
    case McpImportSource::Codex: {
      const std::string codex_home = trimAsciiWhitespace(inheritedEnvUtf8("CODEX_HOME"));
      if (!codex_home.empty()) {
        return resolveAbsolutePath(std::filesystem::path(utf::utf8ToWide(codex_home)) / L"config.toml");
      }
      return resolveAbsolutePath(userHomeDir() / L".codex" / L"config.toml");
    }
    case McpImportSource::ClaudeCode: {
      const std::string claude_dir = trimAsciiWhitespace(inheritedEnvUtf8("CLAUDE_CONFIG_DIR"));
      if (!claude_dir.empty()) {
        return resolveAbsolutePath(std::filesystem::path(utf::utf8ToWide(claude_dir)) / L".claude.json");
      }
      return resolveAbsolutePath(userHomeDir() / L".claude.json");
    }
    case McpImportSource::KimiCode: {
      const std::string kimi_home = trimAsciiWhitespace(inheritedEnvUtf8("KIMI_CODE_HOME"));
      if (!kimi_home.empty()) {
        return resolveAbsolutePath(std::filesystem::path(utf::utf8ToWide(kimi_home)) / L"mcp.json");
      }
      return resolveAbsolutePath(userHomeDir() / L".kimi-code" / L"mcp.json");
    }
    case McpImportSource::ZCode: {
      return resolveAbsolutePath(envUserHome() / L".zcode" / L"cli" / L"config.json");
    }
    case McpImportSource::Antigravity: {
      // 复用 ZCode 相同的 HOME / USERPROFILE 定位规则，没有 Antigravity 专属环境变量
      return resolveAbsolutePath(envUserHome() / L".gemini" / L"config" / L"mcp_config.json");
    }
  }
  return resolveAbsolutePath(userHomeDir() / L".codex" / L"config.toml");
}

McpImportAllScan discoverAllExternalMcpServers(
    const std::vector<compat::McpServerConfig>& existing_rows,
    const std::vector<std::string>& reserved_official_names,
    std::string_view hmac_key,
    const std::filesystem::path& codex_override_path,
    const std::filesystem::path& claude_override_path,
    const std::filesystem::path& kimi_override_path,
    const std::filesystem::path& zcode_override_path,
    const std::filesystem::path& antigravity_override_path) {
  const auto taken_holders = buildTakenHolders(existing_rows, reserved_official_names);
  std::unordered_map<std::string, bool> dir_exists_cache;

  const std::filesystem::path codex_path =
      codex_override_path.empty() ? locateExternalMcpConfig(McpImportSource::Codex) : codex_override_path;
  const std::filesystem::path claude_path =
      claude_override_path.empty() ? locateExternalMcpConfig(McpImportSource::ClaudeCode) : claude_override_path;
  const std::filesystem::path kimi_path =
      kimi_override_path.empty() ? locateExternalMcpConfig(McpImportSource::KimiCode) : kimi_override_path;
  const std::filesystem::path zcode_path =
      zcode_override_path.empty() ? locateExternalMcpConfig(McpImportSource::ZCode) : zcode_override_path;
  const std::filesystem::path antigravity_path = antigravity_override_path.empty()
      ? locateExternalMcpConfig(McpImportSource::Antigravity)
      : antigravity_override_path;

  McpImportAllScan result;
  result.codex = scanSingleSourceFile(McpImportSource::Codex, codex_path, existing_rows,
                                      taken_holders, dir_exists_cache, hmac_key);
  result.claude_code = scanSingleSourceFile(McpImportSource::ClaudeCode, claude_path, existing_rows,
                                            taken_holders, dir_exists_cache, hmac_key);
  result.kimi_code = scanSingleSourceFile(McpImportSource::KimiCode, kimi_path, existing_rows,
                                          taken_holders, dir_exists_cache, hmac_key);
  result.zcode = scanSingleSourceFile(McpImportSource::ZCode, zcode_path, existing_rows,
                                      taken_holders, dir_exists_cache, hmac_key);
  result.antigravity = scanSingleSourceFile(McpImportSource::Antigravity, antigravity_path, existing_rows,
                                            taken_holders, dir_exists_cache, hmac_key);

  // 统计跨全部 5 个来源可导入项的归一化名称频次（>= 2 标 same_name_conflict）并计算默认勾选态
  std::unordered_map<std::string, size_t> norm_counts;
  auto countScan = [&](const McpImportSourceScan& s) {
    for (const auto& item : s.items) {
      if (item.importable()) ++norm_counts[compat::makeMcpCredentialRef(item.name, "")];
    }
  };
  countScan(result.codex);
  countScan(result.claude_code);
  countScan(result.kimi_code);
  countScan(result.zcode);
  countScan(result.antigravity);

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
  applyCrossSourceFlags(result.kimi_code);
  applyCrossSourceFlags(result.zcode);
  applyCrossSourceFlags(result.antigravity);
  return result;
}

}  // namespace dsh::proto
