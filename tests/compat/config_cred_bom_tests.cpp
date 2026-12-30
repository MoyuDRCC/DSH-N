#include "common/test_harness.h"

#include "base/utf.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/locks.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "proto/mcp_config_importer.h"

#include <fstream>
#include <sstream>
#include <string>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

using namespace dsh;
using dsh::test::ScopedTempDir;

std::string readWholeFile(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// 1) UTF-8 BOM 剥离工具与 .credentials.yaml / .env 多层回退（含 has_env_fallback）
void testBomAndCredentialEnvFallback() {
  DSH_CHECK(utf::stripUtf8Bom("\xEF\xBB\xBFhello") == "hello");
  DSH_CHECK(utf::stripUtf8Bom("hello") == "hello");
  DSH_CHECK(utf::stripUtf8Bom("\xEF\xBB") == "\xEF\xBB");
  std::string in_place = "\xEF\xBB\xBF中文UTF8";
  utf::stripUtf8BomInPlace(in_place);
  DSH_CHECK(in_place == "中文UTF8");

  // parseDotEnv 应正确跳过首部 BOM 并保留首键
  auto env_map = compat::CredentialStore::parseDotEnv("\xEF\xBB\xBF" "FIRST_KEY=alpha_123\nSECOND_KEY=\"beta_456\"\n");
  DSH_CHECK(env_map["FIRST_KEY"] == "alpha_123");
  DSH_CHECK(env_map["SECOND_KEY"] == "beta_456");

  // 带 UTF-8 BOM 的 .credentials.yaml + $DSH_HOME/.env 与 <cwd>/.env 优先级回退
  ScopedTempDir home("dsh_cred_home_");
  ScopedTempDir proj("dsh_cred_proj_");
  home.writeText(".credentials.yaml",
                 "\xEF\xBB\xBF" "version: 1\nrefs:\n  DSH_TEST_REF_ALPHA: managed-secret-9999\n");
  home.writeText(".env", "\xEF\xBB\xBF" "DSH_TEST_REF_ALPHA=home-env-secret\nDSH_TEST_REF_BETA=home-only-beta\n");
  proj.writeText(".env", "DSH_TEST_REF_ALPHA=proj-env-secret\n");

  compat::CredentialStore store(home.path, proj.path);
  auto r_alpha = store.resolve("DSH_TEST_REF_ALPHA");
  DSH_CHECK(r_alpha.ok() && r_alpha.value().has_value());
  DSH_CHECK(r_alpha.value()->source == compat::CredentialSource::ManagedFile);
  DSH_CHECK(r_alpha.value()->secret.expose() == "managed-secret-9999");

  // ManagedFile 存在且底层 .env 也有同名回退时，has_env_fallback 必须为 true
  auto d_alpha = store.describe("DSH_TEST_REF_ALPHA");
  DSH_CHECK(d_alpha.ok() && d_alpha.value().configured);
  DSH_CHECK(d_alpha.value().source == compat::CredentialSource::ManagedFile);
  DSH_CHECK(d_alpha.value().has_env_fallback);

  // 移除托管密钥后应平滑回退至 <cwd>/.env（优先级高于 $DSH_HOME/.env）
  DSH_CHECK(store.unsetRef("DSH_TEST_REF_ALPHA").ok());
  auto r_alpha2 = store.resolve("DSH_TEST_REF_ALPHA");
  DSH_CHECK(r_alpha2.ok() && r_alpha2.value().has_value());
  DSH_CHECK(r_alpha2.value()->source == compat::CredentialSource::ProjectDotEnv);
  DSH_CHECK(r_alpha2.value()->secret.expose() == "proj-env-secret");

  auto r_beta = store.resolve("DSH_TEST_REF_BETA");
  DSH_CHECK(r_beta.ok() && r_beta.value().has_value());
  DSH_CHECK(r_beta.value()->source == compat::CredentialSource::HomeDotEnv);
  DSH_CHECK(r_beta.value()->secret.expose() == "home-only-beta");
}

// 2) ui-cua 与 cua-windows 键位拆分、双向顺序优先级及保存写回校验
void testCuaCordisSplitAndPrecedence() {
#ifdef _WIN32
  DSH_CHECK(compat::kDefaultCuaEnabled == true);
#else
  DSH_CHECK(compat::kDefaultCuaEnabled == false);
#endif

  // 情况 A：cua-windows 在前、ui-cua 在后（含旧版遗留 offerSkill/approvalTimeoutMs），cua-windows 必须严格胜出
  {
    ScopedTempDir home("dsh_cua_ord_a_");
    home.writeText("profiles/desktop/cordis.patch.yml",
                   "\xEF\xBB\xBF"
                   "- id: cua-windows\n"
                   "  config:\n"
                   "    offerSkill: false\n"
                   "    approvalTimeoutMs: 45000\n"
                   "- id: ui-cua\n"
                   "  config:\n"
                   "    enabled: true\n"
                   "    blockSystemInput: false\n"
                   "    blockPreview: true\n"
                   "    blockAnimations: true\n"
                   "    offerSkill: true\n"
                   "    approvalTimeoutMs: 12000\n");
    compat::ConfigStore cs(home.path);
    auto loaded = cs.load();
    DSH_CHECK(loaded.ok());
    const auto& p = loaded.value().plugins.at("computer-use");
    DSH_CHECK(p.enabled == true);
    DSH_CHECK(p.config.value("block_system_input", true) == false);
    DSH_CHECK(p.config.value("block_preview", false) == true);
    DSH_CHECK(p.config.value("block_animations", false) == true);
    DSH_CHECK(p.config.value("offer_skill", true) == false);
    DSH_CHECK(p.config.value("approval_timeout_ms", 0) == 45000);
  }

  // 情况 B：ui-cua 在前、cua-windows 在后，同样由 cua-windows 覆盖；save() 拆分写回不串键
  {
    ScopedTempDir home("dsh_cua_ord_b_");
    home.writeText("profiles/desktop/cordis.patch.yml",
                   "- id: ui-cua\n"
                   "  config:\n"
                   "    enabled: false\n"
                   "    offerSkill: true\n"
                   "    approvalTimeoutMs: 10000\n"
                   "- id: cua-windows\n"
                   "  config:\n"
                   "    offerSkill: false\n"
                   "    approvalTimeoutMs: false\n");
    compat::ConfigStore cs(home.path);
    auto loaded = cs.load();
    DSH_CHECK(loaded.ok());
    auto cfg = loaded.value();
    DSH_CHECK(cfg.plugins["computer-use"].enabled == false);
    DSH_CHECK(cfg.plugins["computer-use"].config.value("offer_skill", true) == false);
    DSH_CHECK(cfg.plugins["computer-use"].config.value("approval_timeout_ms", -1) == 0);

    // 写回后验证 ui-cua 与 cua-windows 各自只携带所属键
    cfg.plugins["computer-use"].enabled = true;
    cfg.plugins["computer-use"].config["block_preview"] = true;
    cfg.plugins["computer-use"].config["offer_skill"] = false;
    cfg.plugins["computer-use"].config["approval_timeout_ms"] = 60000;
    DSH_CHECK(cs.save(cfg).ok());

    const std::string patch = readWholeFile(cs.cordisPatchPath());
    const size_t pos_ui = patch.find("id: ui-cua");
    const size_t pos_win = patch.find("id: cua-windows");
    DSH_CHECK(pos_ui != std::string::npos && pos_win != std::string::npos);

    auto reloaded = cs.load();
    DSH_CHECK(reloaded.ok());
    DSH_CHECK(reloaded.value().plugins["computer-use"].enabled == true);
    DSH_CHECK(reloaded.value().plugins["computer-use"].config.value("block_preview", false) == true);
    DSH_CHECK(reloaded.value().plugins["computer-use"].config.value("offer_skill", true) == false);
    DSH_CHECK(reloaded.value().plugins["computer-use"].config.value("approval_timeout_ms", 0) == 60000);

    // 嵌套 inputGap/standaloneRunCode 与 screenshotTarget/maxClipboardBytes 必须经 cordis 往返持久化
    auto nested_cfg = reloaded.value();
    auto& ccfg = nested_cfg.plugins["computer-use"].config;
    ccfg["inputGap"] = nlohmann::json::parse(R"JSON({
      "show": {"quietForMs": 700, "maxWaitMs": 2500, "events": "all"},
      "activate": {"quietForMs": 1200, "maxWaitMs": 4500, "events": "keyboard"},
      "useSystemInput": {"quietForMs": 600, "maxWaitMs": 1300, "events": "all"}
    })JSON");
    ccfg["standaloneRunCode"] = nlohmann::json::parse(R"JSON({
      "runtime": {"timeoutMs": 130000, "maxTimeoutMs": 610000, "maxOutputBytes": 1048576, "maxOldGenerationSizeMb": 768},
      "executor": {"maxSubCallsPerMinute": 2048, "maxParallelSubCalls": 12, "unknownFutureSetting": true}
    })JSON");
    ccfg["screenshotTarget"] = {{"longEdge", 1280}, {"maxBytes", 1048576}};
    ccfg["maxClipboardBytes"] = 1048576;
    DSH_CHECK(cs.save(nested_cfg).ok());
    auto nested_loaded = cs.load();
    DSH_CHECK(nested_loaded.ok());
    const auto& ncfg = nested_loaded.value().plugins["computer-use"].config;
    DSH_CHECK(ncfg.value("maxClipboardBytes", 0) == 1048576);
    DSH_CHECK(ncfg.value("screenshotTarget", nlohmann::json()).value("longEdge", 0) == 1280);
    DSH_CHECK(ncfg.value("screenshotTarget", nlohmann::json()).value("maxBytes", 0) == 1048576);
    DSH_CHECK(ncfg.value("inputGap", nlohmann::json()).value("show", nlohmann::json()).value("quietForMs", 0) == 700);
    DSH_CHECK(ncfg.value("inputGap", nlohmann::json()).value("activate", nlohmann::json()).value("maxWaitMs", 0) == 4500);
    DSH_CHECK(ncfg.value("inputGap", nlohmann::json()).value("useSystemInput", nlohmann::json()).value("events", std::string{}) == "all");
    DSH_CHECK(ncfg.value("standaloneRunCode", nlohmann::json()).value("runtime", nlohmann::json()).value("timeoutMs", 0) == 130000);
    DSH_CHECK(ncfg.value("standaloneRunCode", nlohmann::json()).value("runtime", nlohmann::json()).value("maxOldGenerationSizeMb", 0) == 768);
    DSH_CHECK(ncfg.value("standaloneRunCode", nlohmann::json()).value("executor", nlohmann::json()).value("maxParallelSubCalls", 0) == 12);
    DSH_CHECK(ncfg.value("standaloneRunCode", nlohmann::json()).value("executor", nlohmann::json()).value("unknownFutureSetting", false) == true);

    // 恢复默认（删除覆盖）后重载不再出现这些共享键
    auto cleared_cfg = nested_loaded.value();
    auto& cclear = cleared_cfg.plugins["computer-use"].config;
    cclear.erase("inputGap");
    cclear.erase("standaloneRunCode");
    cclear.erase("screenshotTarget");
    cclear.erase("maxClipboardBytes");
    DSH_CHECK(cs.save(cleared_cfg).ok());
    auto cleared_loaded = cs.load();
    DSH_CHECK(cleared_loaded.ok());
    const auto& rcfg = cleared_loaded.value().plugins["computer-use"].config;
    DSH_CHECK(!rcfg.contains("inputGap") && !rcfg.contains("standaloneRunCode") &&
              !rcfg.contains("screenshotTarget") && !rcfg.contains("maxClipboardBytes"));
  }

  // 情况 C：blockSystemInput 缺省为 false，显式 true 才写入，恢复默认后清理该键
  {
    ScopedTempDir home("dsh_cua_ord_c_");
    home.writeText("profiles/desktop/cordis.patch.yml",
                   "- id: ui-cua\n"
                   "  config:\n"
                   "    enabled: true\n");
    compat::ConfigStore cs(home.path);
    auto loaded = cs.load();
    DSH_CHECK(loaded.ok());
    auto cfg = loaded.value();
    DSH_CHECK(cfg.plugins.at("computer-use").config.value("block_system_input", true) == false);

    cfg.plugins["computer-use"].config["block_system_input"] = true;
    DSH_CHECK(cs.save(cfg).ok());
    DSH_CHECK(readWholeFile(cs.cordisPatchPath()).find("blockSystemInput: true") != std::string::npos);
    auto blocked_loaded = cs.load();
    DSH_CHECK(blocked_loaded.ok());
    DSH_CHECK(blocked_loaded.value().plugins.at("computer-use").config.value("block_system_input", false) == true);

    auto allowed_cfg = blocked_loaded.value();
    allowed_cfg.plugins["computer-use"].config["block_system_input"] = false;
    DSH_CHECK(cs.save(allowed_cfg).ok());
    DSH_CHECK(readWholeFile(cs.cordisPatchPath()).find("blockSystemInput") == std::string::npos);
    auto allowed_loaded = cs.load();
    DSH_CHECK(allowed_loaded.ok());
    const auto& allowed_loaded_cfg = allowed_loaded.value().plugins.at("computer-use").config;
    DSH_CHECK(!allowed_loaded_cfg.contains("block_system_input") ||
              allowed_loaded_cfg.value("block_system_input", true) == false);
  }
}

// 3) 重复提供商定义合并（upsertProviderProfile）必须保留 reasoningEfforts: false 与空映射 {}
void testUpsertProviderPreservesReasoningEffortsFalse() {
  ScopedTempDir home("dsh_upsert_re_");
  home.writeText("profiles/desktop/cordis.patch.yml",
                 "- id: llm-pi-ai\n"
                 "  config:\n"
                 "    providers:\n"
                 "      custom-a:\n"
                 "        api: openai-completions\n"
                 "        baseURL: https://a.example/v1\n"
                 "        apiKeyEnv: CUSTOM_A_KEY\n"
                 "        models:\n"
                 "          - id: m-no-think\n"
                 "            reasoningEfforts: false\n"
                 "          - id: m-empty-map\n"
                 "            reasoningEfforts: {}\n"
                 "- id: llm-pi-ai\n"
                 "  config:\n"
                 "    providers:\n"
                 "      custom-a:\n"
                 "        api: openai-completions\n"
                 "        baseURL: https://a.example/v1\n"
                 "        apiKeyEnv: CUSTOM_A_KEY\n"
                 "        models:\n"
                 "          - id: m-no-think\n"
                 "            contextWindow: 65536\n"
                 "          - id: m-empty-map\n"
                 "            maxTokens: 4096\n");

  home.writeText("dsh-native/config.json",
                 "\xEF\xBB\xBF{\"trayNoticeShown\":true,\"updateChannel\":\"stable\"}\n");
  compat::ConfigStore cs(home.path);
  auto loaded = cs.load();
  DSH_CHECK(loaded.ok());
  DSH_CHECK(loaded.ok() && loaded.value().tray_notice_shown && loaded.value().update_channel == "stable");
  // 带 BOM 的 dsh-native/config.json 就地局部更新更新渠道同样必须成功
  DSH_CHECK(cs.saveNativeUpdateFields("develop", true).ok());
  auto reloaded = cs.load();
  DSH_CHECK(reloaded.ok() && reloaded.value().update_channel == "develop" && reloaded.value().update_channel_unlocked);
  const compat::ModelRouteProfile* prof = nullptr;
  for (const auto& p : loaded.value().custom_providers) {
    if (p.provider_id == "custom-a") {
      prof = &p;
      break;
    }
  }
  DSH_CHECK(prof != nullptr && prof->models.size() == 2);
  if (prof && prof->models.size() == 2) {
    const auto& m0 = prof->models[0];
    const auto& m1 = prof->models[1];
    DSH_CHECK(m0.id == "m-no-think" && m0.context_window == 65536);
    DSH_CHECK(m0.reasoning_efforts_specified && !m0.has_reasoning_efforts);
    DSH_CHECK(m1.id == "m-empty-map" && m1.max_tokens == 4096);
    DSH_CHECK(m1.reasoning_efforts_specified && m1.has_reasoning_efforts && m1.reasoning_efforts.empty());
  }
}

// 4) 外部 MCP 导入器（含 Kimi Code / ZCode / BOM / type:null / 跨源同名冲突与凭据剥离）
void testMcpImporterKimiZcodeAndBom() {
  ScopedTempDir dir("dsh_mcp_imp_");
  const auto codex_path = dir.writeText(
      "codex.toml",
      "\xEF\xBB\xBF[mcp_servers.shared_srv]\n"
      "command = \"npx\"\n"
      "args = [\"-y\", \"@demo/srv\"]\n");
  const auto kimi_path = dir.writeText(
      "kimi.json",
      "\xEF\xBB\xBF{\"mcpServers\":{"
      "\"shared_srv\":{\"command\":\"uvx\",\"args\":[\"demo-srv\"],\"env\":{\"SECRET\":\"leak\"}},"
      "\"kimi_only\":{\"url\":\"https://mcp.kimi.example/rpc\",\"headers\":{\"Authorization\":\"Bearer tok\"}}"
      "}}");
  const auto zcode_path = dir.writeText(
      "zcode.json",
      "\xEF\xBB\xBF" "{\"mcp\":{\"servers\":{"
      "\"zcode_null_type\":{\"type\":null,\"command\":\"node\",\"args\":[\"srv.js\"]}"
      "}}}");

  auto scan = proto::discoverAllExternalMcpServers(
      {}, {}, "hmac-test-key", codex_path, dir.path / "missing_claude.json", kimi_path, zcode_path, dir.path / "missing_antigravity.json");

  DSH_CHECK(scan.codex.state == proto::McpImportFileState::Read);
  DSH_CHECK(scan.kimi_code.state == proto::McpImportFileState::Read);
  DSH_CHECK(scan.zcode.state == proto::McpImportFileState::Read);

  // shared_srv 在 Codex 与 Kimi Code 同时出现：标记跨来源冲突且仅首来源默认勾选
  DSH_CHECK(scan.codex.items.size() == 1);
  DSH_CHECK(scan.codex.items[0].same_name_conflict && scan.codex.items[0].default_selected);

  bool saw_kimi_shared = false;
  bool saw_kimi_http = false;
  for (const auto& r : scan.kimi_code.resolved) {
    if (r.preview.name == "shared_srv") {
      saw_kimi_shared = true;
      DSH_CHECK(r.preview.same_name_conflict && !r.preview.default_selected);
      DSH_CHECK(r.server.has_value() && r.server->env.empty());  // env 敏感字段被彻底剥离
    } else if (r.preview.name == "kimi_only") {
      saw_kimi_http = true;
      DSH_CHECK(r.preview.importable() && r.preview.stdio_command_line.empty());
      DSH_CHECK(r.server.has_value() && r.server->headers.empty());  // Authorization 头被剥离
    }
  }
  DSH_CHECK(saw_kimi_shared && saw_kimi_http);

  // ZCode 中 "type": null 不崩溃，回退为合法 stdio 条目
  DSH_CHECK(scan.zcode.items.size() == 1);
  if (!scan.zcode.items.empty()) {
    DSH_CHECK(scan.zcode.items[0].importable());
    DSH_CHECK(scan.zcode.items[0].transport == "stdio");
  }
}

// 7) 凭据文档损坏恢复：分类不泄漏原文、重置改为备份、重启命令行剥离一次性提示
void testCredentialsDocumentRecovery() {
  using compat::CredentialsIssueKind;
  using compat::CredentialStore;
  ScopedTempDir home("dsh_cred_recovery_");
  const auto doc = home.path / ".credentials.yaml";
  const auto writeDoc = [&](const std::string& text) { home.writeText(".credentials.yaml", text); };
  const auto inspect = [&]() { return CredentialStore::inspectDocument(doc); };

  // 合法文档（含 refs、grant 与带 env 的 api-key）以及 BOM/空/纯注释文档均不拒绝
  writeDoc("version: 1\nrefs:\n  DEEPSEEK_API_KEY: sk-SECRET-DO-NOT-LEAK\nrecords:\n"
           "  deepseek-account-platform/default:\n    kind: grant\n    payload:\n      version: 1\n      token: tok\n"
           "  acme/api-key:\n    kind: api-key\n    key: sk-key\n    env:\n      ACME_REGION: us-east\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && !r.value().has_value()); }
  writeDoc("\xEF\xBB\xBFversion: 1\nrefs:\n  DSH_TEST_REF_ALPHA: ok\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && !r.value().has_value()); }
  writeDoc("# only a comment\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && !r.value().has_value()); }
  std::filesystem::remove(doc);
  { auto r = inspect(); DSH_CHECK(r.ok() && !r.value().has_value()); }

  // 语法错误：报告行列，不回显原文
  writeDoc("version: 1\nrefs:\n  A: \"x\"\n  broken\n");
  {
    auto r = inspect();
    DSH_CHECK(r.ok() && r.value().has_value());
    if (r.ok() && r.value().has_value()) {
      const auto& failure = *r.value();
      DSH_CHECK(failure.issue.kind == CredentialsIssueKind::Syntax);
      DSH_CHECK(failure.issue.line.has_value() && *failure.issue.line == 4);
      DSH_CHECK(failure.path == doc);
    }
  }

  // 不支持的版本：只给出分类，描述不含文件中的秘密值
  writeDoc("version: 2\nrefs:\n  A: sk-SECRET-DO-NOT-LEAK\n");
  {
    auto r = inspect();
    DSH_CHECK(r.ok() && r.value().has_value());
    if (r.ok() && r.value().has_value()) {
      DSH_CHECK(r.value()->issue.kind == CredentialsIssueKind::Version);
      const std::string described = CredentialStore::describeDocumentFailure(*r.value());
      DSH_CHECK(described.find("sk-SECRET-DO-NOT-LEAK") == std::string::npos);
    }
  }

  // refs 键名不合规：只给位置，不把可能本身就是秘密的名称写进 issue 或描述
  writeDoc("version: 1\nrefs:\n  \"ssh:legacy\": val\n  \"sk-SECRET-DO-NOT-LEAK\": v\n");
  {
    auto r = inspect();
    DSH_CHECK(r.ok() && r.value().has_value());
    if (r.ok() && r.value().has_value()) {
      const auto& issue = r.value()->issue;
      DSH_CHECK(issue.kind == CredentialsIssueKind::Entry);
      DSH_CHECK(issue.section.has_value() && *issue.section == "refs");
      DSH_CHECK(!issue.key.has_value());
      DSH_CHECK(issue.line.has_value() && *issue.line == 3);
      const std::string described = CredentialStore::describeDocumentFailure(*r.value());
      DSH_CHECK(described.find("ssh:legacy") == std::string::npos);
    }
  }

  // refs 合法键但值为空/引号空串/null/映射：可回显通过语法的键名
  writeDoc("version: 1\nrefs:\n  A:\n");
  {
    auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value());
    if (r.ok() && r.value().has_value()) {
      const auto& issue = r.value()->issue;
      DSH_CHECK(issue.kind == CredentialsIssueKind::Entry);
      DSH_CHECK(issue.section.has_value() && *issue.section == "refs");
      DSH_CHECK(issue.key.has_value() && *issue.key == "A");
    }
  }
  writeDoc("version: 1\nrefs:\n  A: \"\"\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.key == std::optional<std::string>("A")); }
  writeDoc("version: 1\nrefs: {A: null, B: ok}\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.key == std::optional<std::string>("A")); }

  // records 键名不合规：不回显名称
  writeDoc("version: 1\nrecords:\n  Bad_Key:\n    kind: grant\n    payload:\n      x: 1\n");
  {
    auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value());
    if (r.ok() && r.value().has_value()) {
      const auto& issue = r.value()->issue;
      DSH_CHECK(issue.kind == CredentialsIssueKind::Entry);
      DSH_CHECK(issue.section.has_value() && *issue.section == "records");
      DSH_CHECK(!issue.key.has_value());
      DSH_CHECK(CredentialStore::describeDocumentFailure(*r.value()).find("Bad_Key") == std::string::npos);
    }
  }

  // records 合法键：未知 kind、grant 缺 payload、api-key 带 payload 都归 entry 并带键名
  writeDoc("version: 1\nrecords:\n  acme/good:\n    kind: mystery\n    payload:\n      x: 1\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value());
    if (r.ok() && r.value().has_value()) {
      const auto& issue = r.value()->issue;
      DSH_CHECK(issue.kind == CredentialsIssueKind::Entry && issue.section == std::optional<std::string>("records") &&
                issue.key == std::optional<std::string>("acme/good"));
    } }
  writeDoc("version: 1\nrecords:\n  acme/good:\n    kind: grant\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.key == std::optional<std::string>("acme/good")); }
  writeDoc("version: 1\nrecords:\n  acme/good:\n    kind: api-key\n    payload:\n      x: 1\n    key: k\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.key == std::optional<std::string>("acme/good")); }
  writeDoc("version: 1\nrecords:\n  acme/good:\n    kind: grant\n    payload:\n      x: 1\n    extra: 1\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.key == std::optional<std::string>("acme/good")); }

  // 内容布局问题归 content
  writeDoc("foo: bar\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.kind == CredentialsIssueKind::Content); }
  writeDoc("hello\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.kind == CredentialsIssueKind::Content); }
  writeDoc("version: 1\nrefs:\n  - x\n");
  { auto r = inspect(); DSH_CHECK(r.ok() && r.value().has_value() && r.value()->issue.kind == CredentialsIssueKind::Content); }

  // 重置：原文件改名为 .bak-<ms> 备份，内容原样保留；文档已不存在时返回空
  const std::string broken = "version: 2\nrefs:\n  A: sk-SECRET-DO-NOT-LEAK\n";
  writeDoc(broken);
  {
    auto reset = CredentialStore::resetDocument(doc);
    DSH_CHECK(reset.ok() && reset.value().has_value());
    if (reset.ok() && reset.value().has_value()) {
      const std::filesystem::path backup = *reset.value();
      DSH_CHECK(backup.parent_path() == home.path);
      DSH_CHECK(backup.filename().string().starts_with(".credentials.yaml.bak-"));
      DSH_CHECK(!std::filesystem::exists(doc));
      DSH_CHECK(std::filesystem::exists(backup));
      DSH_CHECK(readWholeFile(backup) == broken);
    }
  }
  {
    auto reset = CredentialStore::resetDocument(doc);
    DSH_CHECK(reset.ok() && !reset.value().has_value());
  }
  const auto inspect_missing = inspect();
  DSH_CHECK(inspect_missing.ok() && !inspect_missing.value().has_value());
#if defined(_WIN32)
  // 文件被独占打开（不含共享删除）时改名失败：返回 RESET_FAILED，原文件与内容保持不变
  const std::string locked_text = "version: 1\nrefs:\n  A: keep-me\n";
  writeDoc(locked_text);
  HANDLE lock = CreateFileW(doc.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
  DSH_CHECK(lock != INVALID_HANDLE_VALUE);
  {
    auto reset = CredentialStore::resetDocument(doc);
    DSH_CHECK(!reset.ok());
    if (!reset.ok()) DSH_CHECK(reset.error().code == "CREDENTIALS_DOCUMENT_RESET_FAILED");
    DSH_CHECK(std::filesystem::exists(doc));
    DSH_CHECK(readWholeFile(doc) == locked_text);
  }
  CloseHandle(lock);
  {
    auto reset = CredentialStore::resetDocument(doc);
    DSH_CHECK(reset.ok() && reset.value().has_value());
  }
#endif

  // 重启命令行：默认剥离 --credentials-reset；带引号路径与其他参数原样保留；提示只追加一次
  const std::wstring base = L"\"C:\\Program Files\\DSH\\dsh.exe\" --dsh-home \"C:\\a b\\x\"";
  DSH_CHECK(CredentialStore::relaunchCommandLine(base, false) == base);
  DSH_CHECK(CredentialStore::relaunchCommandLine(base + L" --credentials-reset", false) == base);
  DSH_CHECK(CredentialStore::relaunchCommandLine(base, true) == base + L" --credentials-reset");
  DSH_CHECK(CredentialStore::relaunchCommandLine(base + L" --credentials-reset --flag", false) ==
            base + L" --flag");
  DSH_CHECK(CredentialStore::relaunchCommandLine(L"x --credentials-reset --credentials-reset", true) ==
            L"x --credentials-reset");

  // 严格全路径：损坏文档在解析、枚举、记录读取与所有写入入口都被拒绝，不静默跳过也不回退环境变量
  {
    ScopedTempDir strict_home("dsh_cred_strict_");
    strict_home.writeText(".env", "GOOD_REF=env-fallback\n");
    const auto strict_doc = strict_home.path / ".credentials.yaml";
    const std::string invalid_text =
        "version: 1\nrefs:\n  GOOD_REF: sk-secret\n  \"sk-BAD-NAME-DO-NOT-LEAK\": v\n";
    strict_home.writeText(".credentials.yaml", invalid_text);
    compat::CredentialStore strict_store(strict_home.path);
    const auto expect_invalid = [](const dsh::Error& error) {
      DSH_CHECK(error.code == "CREDENTIALS_DOCUMENT_INVALID");
      DSH_CHECK(error.message.find("invalid document at") != std::string::npos);
      DSH_CHECK(error.message.find("sk-BAD-NAME-DO-NOT-LEAK") == std::string::npos);
      DSH_CHECK(error.message.find("sk-secret") == std::string::npos);
    };

    auto resolved = strict_store.resolve("GOOD_REF");
    DSH_CHECK(!resolved.ok());
    if (!resolved.ok()) expect_invalid(resolved.error());
    auto described = strict_store.describe("GOOD_REF");
    DSH_CHECK(!described.ok());
    if (!described.ok()) expect_invalid(described.error());
    auto refs = strict_store.listManagedRefs();
    DSH_CHECK(!refs.ok());
    if (!refs.ok()) expect_invalid(refs.error());
    auto grant = strict_store.readGrantRecord("acme/good");
    DSH_CHECK(!grant.ok());
    if (!grant.ok()) expect_invalid(grant.error());
    auto grant_json = strict_store.readGrantJsonRecord("acme/good");
    DSH_CHECK(!grant_json.ok());
    if (!grant_json.ok()) expect_invalid(grant_json.error());
    auto api_key = strict_store.readApiKeyRecord("acme/good");
    DSH_CHECK(!api_key.ok());
    if (!api_key.ok()) expect_invalid(api_key.error());
    auto api_env = strict_store.readApiKeyRecordEnv("acme/good");
    DSH_CHECK(!api_env.ok());
    if (!api_env.ok()) expect_invalid(api_env.error());
    auto api_fields = strict_store.readApiKeyRecordFields("acme/good");
    DSH_CHECK(!api_fields.ok());
    if (!api_fields.ok()) expect_invalid(api_fields.error());

    // 写入入口同样拒绝损坏文档，且不得调用回调或改动原文件
    auto set_ref = strict_store.setRef("NEW_REF", "v");
    DSH_CHECK(!set_ref.ok());
    if (!set_ref.ok()) expect_invalid(set_ref.error());
    auto unset_ref = strict_store.unsetRef("GOOD_REF");
    DSH_CHECK(!unset_ref.ok());
    if (!unset_ref.ok()) expect_invalid(unset_ref.error());
    auto write_grant = strict_store.writeGrantJsonRecord("acme/new", nlohmann::json::object());
    DSH_CHECK(!write_grant.ok());
    if (!write_grant.ok()) expect_invalid(write_grant.error());
    bool callback_called = false;
    auto modify_grant = strict_store.modifyGrantJsonRecord(
        "acme/new", [&callback_called](const std::optional<nlohmann::json>&) {
          callback_called = true;
          return Result<std::optional<nlohmann::json>>{std::optional<nlohmann::json>{nlohmann::json::object()}};
        });
    DSH_CHECK(!modify_grant.ok() && !callback_called);
    if (!modify_grant.ok()) expect_invalid(modify_grant.error());
    auto deleted = strict_store.deleteRecord("acme/good");
    DSH_CHECK(!deleted.ok());
    if (!deleted.ok()) expect_invalid(deleted.error());
    auto write_api = strict_store.writeApiKeyRecord("acme/new", "k");
    DSH_CHECK(!write_api.ok());
    if (!write_api.ok()) expect_invalid(write_api.error());
    DSH_CHECK(readWholeFile(strict_doc) == invalid_text);

    // 修复为合法文档后所有读取恢复；BOM 仍被统一剥离后校验
    const std::string valid_text =
        "\xEF\xBB\xBF" "version: 1\nrefs:\n  GOOD_REF: managed-secret\nrecords:\n"
        "  acme/good:\n    kind: grant\n    payload:\n      version: 1\n      token: tok\n"
        "  acme/api:\n    kind: api-key\n    key: k\n    env:\n      ACME_REGION: us\n";
    strict_home.writeText(".credentials.yaml", valid_text);
    auto fixed_ref = strict_store.resolve("GOOD_REF");
    DSH_CHECK(fixed_ref.ok() && fixed_ref.value().has_value());
    if (fixed_ref.ok() && fixed_ref.value().has_value()) {
      DSH_CHECK(fixed_ref.value()->source == compat::CredentialSource::ManagedFile);
      DSH_CHECK(fixed_ref.value()->secret.expose() == "managed-secret");
    }
    auto fixed_grant = strict_store.readGrantRecord("acme/good");
    DSH_CHECK(fixed_grant.ok() && fixed_grant.value().has_value());
    if (fixed_grant.ok() && fixed_grant.value().has_value()) {
      DSH_CHECK(fixed_grant.value()->at("token") == "tok");
    }
    auto fixed_api = strict_store.readApiKeyRecordFields("acme/api");
    DSH_CHECK(fixed_api.ok() && fixed_api.value().has_value());
    if (fixed_api.ok() && fixed_api.value().has_value()) {
      DSH_CHECK(fixed_api.value()->key == std::optional<std::string>("k"));
      DSH_CHECK(fixed_api.value()->env.size() == 1 && fixed_api.value()->env[0].first == "ACME_REGION" &&
                fixed_api.value()->env[0].second == "us");
    }
  }
}

// 原子写长路径回归：覆盖 219（旧实现无 \\?\ 前缀但临时名恰好达 260）与 >=260 全路径，以及深层会话日志创建。
void testAtomicWriteLongPaths() {
#if defined(_WIN32)
  using namespace dsh::compat;
  ScopedTempDir tmp("dsh_long_atomic_");
  auto makeTargetOfLength = [&](size_t exact_len, const std::wstring& leaf) {
    std::filesystem::path dir = tmp.path;
    std::error_code ec;
    while (true) {
      const size_t cur = dir.wstring().size();
      // 预留叶子名与一个分隔符后，末级目录段需 >= 8 且 <= 180，避免单段超长。
      const size_t remain = exact_len - leaf.size() - cur - 2;
      if (remain >= 8 && remain <= 180) break;
      dir /= std::wstring(40, L'd');
    }
    const size_t last_seg = exact_len - leaf.size() - dir.wstring().size() - 2;
    dir /= std::wstring(last_seg, L'e');
    std::filesystem::create_directories(toNativeLongPath(dir), ec);
    DSH_CHECK(!ec);
    const auto target = dir / leaf;
    DSH_CHECK(target.wstring().size() == exact_len);
    return target;
  };

  for (const size_t len : {size_t{219}, size_t{276}}) {
    const auto target = makeTargetOfLength(len, L"s.jsonl");
    auto first = writeFileAtomic(target, "alpha-payload", false);
    DSH_CHECK(first.ok());
    auto second = writeFileAtomic(target, "beta-replaced-payload", false);
    DSH_CHECK(second.ok());
    const auto native = toNativeLongPath(target);
    DSH_CHECK(stripNativeLongPathPrefix(native) == target);
    DSH_CHECK((native != target) == (len >= 220));
    std::ifstream in(native, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    DSH_CHECK(ss.str() == "beta-replaced-payload");

    size_t entry_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(native.parent_path())) {
      (void)entry;
      ++entry_count;
    }
    DSH_CHECK(entry_count == 1);  // 无临时文件残留
  }

  // 深层 TEMP 下的 SessionStore 创建/追加/冷读：日志全路径 >260。
  auto deep_sessions = makeTargetOfLength(232, L"sessions");
  std::error_code ec;
  std::filesystem::create_directories(toNativeLongPath(deep_sessions), ec);
  DSH_CHECK(!ec);
  SessionStore store(deep_sessions);
  SessionHeader header;
  header.id = "long-path-session";
  header.created_at_ms = 1000;
  header.is_seeded = false;
  auto created = store.createSession(header, {});
  DSH_CHECK(created.ok());
  if (created) {
    const auto log_path = created.value().logPath();
    DSH_CHECK(log_path.wstring().size() >= 260);
    SessionEvent ev;
    ev.type = "user/message";
    ev.seq = 0;
    ev.time_ms = 1100;
    ev.surface_op = true;
    ev.data = nlohmann::json{{"content", nlohmann::json::array({{{"type", "text"}, {"text", "deep"}}})}};
    auto appended = created.value().appendEvents({ev});
    DSH_CHECK(appended.ok());
    created.value().close();
    auto loaded = store.readSession(log_path);
    DSH_CHECK(loaded.ok() && loaded.value().events.size() == 1);
  }
#else
  DSH_CHECK(true);
#endif
}

}  // namespace

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("UTF-8 BOM & CredentialStore env-layer fallback", testBomAndCredentialEnvFallback);
  DSH_RUN_CASE("ui-cua vs cua-windows split, precedence & save", testCuaCordisSplitAndPrecedence);
  DSH_RUN_CASE("upsertProviderProfile preserves reasoningEfforts: false", testUpsertProviderPreservesReasoningEffortsFalse);
  DSH_RUN_CASE("MCP importer Kimi Code / ZCode / BOM / type:null", testMcpImporterKimiZcodeAndBom);
  DSH_RUN_CASE("credentials document recovery", testCredentialsDocumentRecovery);
  DSH_RUN_CASE("atomic write long paths", testAtomicWriteLongPaths);
  return dsh::test::finishAndReturn("dsh_config_cred_bom_tests");
}
