#include "base/crypto.h"
#include "compat/credentials.h"
#include "compat/ssh_host_store.h"
#include "compat/xlsx_reader.h"
#include "exec/ssh/ssh_config.h"
#include "exec/ssh/ssh_session_pool.h"
#include "exec/ssh/ssh_world.h"

#include <zlib.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n';     \
      ++g_failures;                                                                         \
    }                                                                                       \
  } while (0)

struct ScopedTempDir {
  std::filesystem::path dir;
  ScopedTempDir() {
    dir = std::filesystem::temp_directory_path() /
          ("dsh-ssh-xlsx-test-" + dsh::crypto::randomUuidV4());
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

// 1. SSH 工作区 URI、POSIX 远端路径规范化、~ 语法与越界边界测试
void testSshWorkspaceUriAndPosixPathNormalization() {
  using namespace dsh::exec::ssh;

  CHECK(isSshWorkspaceUri("ssh://prod-api/var/www"));
  CHECK(!isSshWorkspaceUri("https://example.com/"));
  CHECK(!isSshWorkspaceUri("ssh://"));

  auto u1 = parseSshWorkspaceUri("ssh://prod-01/srv/app/../backend/");
  CHECK(u1.has_value() && u1->host_id == "prod-01" && u1->remote_path == "/srv/backend");

  // 验证 ~ 与 ~/... 工作区 URI 的双向无损编解码
  const std::string home_uri = formatSshWorkspaceUri("dev-box", "~");
  CHECK(home_uri == "ssh://dev-box/~");
  auto parsed_home = parseSshWorkspaceUri(home_uri);
  CHECK(parsed_home.has_value() && parsed_home->host_id == "dev-box" && parsed_home->remote_path == "~");

  const std::string sub_home_uri = formatSshWorkspaceUri("dev-box", "~/workspace/dsh");
  CHECK(sub_home_uri == "ssh://dev-box/~/workspace/dsh");
  auto parsed_sub = parseSshWorkspaceUri(sub_home_uri);
  CHECK(parsed_sub.has_value() && parsed_sub->remote_path == "~/workspace/dsh");

  // 非法主机名（含空格、@、路径穿越）拒绝解析
  CHECK(!parseSshWorkspaceUri("ssh://root@prod/var").has_value());
  CHECK(!parseSshWorkspaceUri("ssh://bad host/var").has_value());

  // Windows 反斜杠自动归一为远端 POSIX '/'，且根目录 .. 截断、大小写严格敏感
  CHECK(normalizeRemotePosixPath("src\\exec\\./ssh/../world.cpp", "/repo") == "/repo/src/exec/world.cpp");
  CHECK(normalizeRemotePosixPath("../../../etc/passwd", "/repo/sub") == "/etc/passwd");
  CHECK(normalizeRemotePosixPath("~", "/ignored") == "~");
  CHECK(normalizeRemotePosixPath("~/a/b/../c", "/ignored") == "~/a/c");

  CHECK(isRemotePosixSubpath("/repo/app", "/repo/app"));
  CHECK(isRemotePosixSubpath("/repo/app/src/main.cpp", "/repo/app"));
  CHECK(!isRemotePosixSubpath("/repo/app2/main.cpp", "/repo/app"));
  CHECK(!isRemotePosixSubpath("/Repo/app/main.cpp", "/repo/app"));  // POSIX 大小写敏感

  // POSIX 单引号转义（含内嵌单引号安全闭合）
  CHECK(shellQuotePosixSingle("hello 'world' $HOME") == "'hello '\\''world'\\'' $HOME'");
}

// 2. SshHostStore 凭据持久化、~/.ssh/config Include/通配符解析与 SshWorld 沙箱边界测试
void testSshHostStoreConfigMergeAndWorldBounds() {
  ScopedTempDir tmp;
  auto store = std::make_shared<dsh::compat::SshHostStore>(tmp.dir);
  CHECK(!store->hasAgentEnabledHost());

  // 构造带 Include 子配置与通配符首匹配语义的模拟 ~/.ssh/config
  const auto ssh_dir = tmp.dir / "dot_ssh";
  std::filesystem::create_directories(ssh_dir / "conf.d");
  {
    std::ofstream inc(ssh_dir / "conf.d" / "corp.conf", std::ios::binary | std::ios::trunc);
    inc << "Host gpu-node\n"
           "  HostName 10.88.1.50\n"
           "  User researcher\n"
           "  Port 2222\n"
           "  ProxyJump bastion\n\n"
           "Host bastion\n"
           "  HostName 203.0.113.10\n"
           "  User jumpuser\n";
  }
  const auto main_cfg = ssh_dir / "config";
  {
    std::ofstream cfg(main_cfg, std::ios::binary | std::ios::trunc);
    cfg << "Include conf.d/*.conf\n\n"
           "Host gpu-*\n"
           "  User fallback_ignored\n"
           "  ServerAliveInterval 25\n";
  }

  // 系统自动发现的主机默认不开放普通会话 AI 工具直连（防零点击横向渗透）
  auto synced = store->syncSystemSshConfig(main_cfg);
  CHECK(synced.ok() && *synced == 2);
  CHECK(!store->hasAgentEnabledHost());
  auto disc_gpu = store->findById("gpu-node");
  CHECK(disc_gpu.has_value() && !disc_gpu->agent_tool_enabled && disc_gpu->from_ssh_config);

  // 验证 OpenSSH 首匹配优先级：gpu-node 取首个 User=researcher，同时继承后续通配段的 ServerAliveInterval=25
  auto ep_res = dsh::exec::ssh::resolveSshEndpoint(*store, "gpu-node", main_cfg);
  CHECK(ep_res.ok());
  if (ep_res.ok()) {
    CHECK(ep_res->host == "10.88.1.50");
    CHECK(ep_res->port == 2222);
    CHECK(ep_res->user == "researcher");
    CHECK(ep_res->proxy_jump == "bastion");
    CHECK(ep_res->keepalive_interval_sec == 25);
  }

  // 用户显式保存的主机配置默认启用 agent_tool_enabled，且密码落入加密 CredentialStore
  dsh::compat::SshHostProfile explicit_prof;
  explicit_prof.id = "prod-ro";
  explicit_prof.host = "198.51.100.42";
  explicit_prof.port = 22;
  explicit_prof.user = "deploy";
  explicit_prof.auth_kind = "password";
  explicit_prof.default_remote_dir = "/srv/prod";
  explicit_prof.agent_tool_enabled = true;
  explicit_prof.read_only = true;

  auto saved = store->upsert(explicit_prof, "S3cr3t!Pass");
  CHECK(saved.ok());
  CHECK(store->hasAgentEnabledHost());
  CHECK(store->hasSecret("prod-ro"));
  CHECK(dsh::compat::CredentialStore::isValidRefName(saved->credential_ref));
  CHECK(std::filesystem::exists(tmp.dir / "dsh-native" / "ssh_hosts.json"));
  CHECK(std::filesystem::exists(tmp.dir / "dsh-native" / ".ssh-credentials.yaml"));
  CHECK(!std::filesystem::exists(tmp.dir / ".credentials.yaml"));
  CHECK(!std::filesystem::exists(tmp.dir / "storages" / "ssh_hosts.json"));
  CHECK(dsh::compat::SshHostStore::makeSecretCredentialRef("k40") == "ssh_secret_k40");
  CHECK(dsh::compat::SshHostStore::makeSecretCredentialRef("43.153.75.91") ==
        "ssh_secret_43_153_75_91_7b556643");
  CHECK(dsh::compat::SshHostStore::makeSecretCredentialRef("prod-ro") !=
        dsh::compat::SshHostStore::makeSecretCredentialRef("prod_ro"));
  CHECK(dsh::compat::SshHostStore::makeSecretCredentialRef("prod-ro") !=
        dsh::compat::SshHostStore::makeSecretCredentialRef("prod.ro"));
  auto secret_back = store->readSecret(*saved);
  CHECK(secret_back.has_value() && *secret_back == "S3cr3t!Pass");

  // 验证重新实例化 SshHostStore 后内存凭据缓存正确恢复，且切回 agent 认证会同步清理旧密码
  {
    dsh::compat::SshHostStore reloaded(tmp.dir);
    CHECK(reloaded.hasSecret("prod-ro"));
    dsh::compat::SshHostProfile as_agent = *saved;
    as_agent.auth_kind = "agent";
    auto switched = reloaded.upsert(as_agent, std::nullopt);
    CHECK(switched.ok());
    CHECK(switched->credential_ref.empty());
    CHECK(!reloaded.hasSecret("prod-ro"));
    auto verify_iso = dsh::compat::CredentialStore::managedFileOnly(
        tmp.dir / "dsh-native" / ".ssh-credentials.yaml");
    auto stale = verify_iso.resolve(saved->credential_ref);
    CHECK(stale.ok() && !stale->has_value());
    // 恢复 password 供后续 SshWorld 用例继续复用 prod-ro
    CHECK(store->upsert(explicit_prof, "S3cr3t!Pass").ok());
  }

  // 验证 managedFileOnly 凭据库绝不回退读取进程环境变量或同目录 .env
  {
    ScopedTempDir iso_tmp;
    {
      std::ofstream env_f(iso_tmp.dir / ".env", std::ios::binary | std::ios::trunc);
      env_f << "ISO_ONLY_KEY=should_not_leak\n";
    }
    auto iso_store = dsh::compat::CredentialStore::managedFileOnly(iso_tmp.dir / ".ssh-credentials.yaml");
    auto r_none = iso_store.resolve("ISO_ONLY_KEY");
    CHECK(r_none.ok() && !r_none->has_value());
    auto r_env = iso_store.resolve("PATH");
    CHECK(r_env.ok() && !r_env->has_value());
    CHECK(iso_store.setRef("ISO_ONLY_KEY", "isolated-secret").ok());
    auto r_hit = iso_store.resolve("ISO_ONLY_KEY");
    CHECK(r_hit.ok() && r_hit->has_value() && (*r_hit)->secret.expose() == "isolated-secret");
  }

  // 验证 CredentialStore 严格全路径校验：合法文档可读并支持复杂值无损往返，非法文档整体拒绝
  {
    ScopedTempDir cred_tmp;
    const auto doc_path = cred_tmp.dir / ".credentials.yaml";
    const auto writeDoc = [&](const std::string& text) {
      std::ofstream raw_yaml(doc_path, std::ios::binary | std::ios::trunc);
      raw_yaml << text;
    };
    writeDoc("version: 1\n"
             "refs: # inline header comment\n"
             "  PLAIN_KEY: sk-plain-123 # trailing comment\n"
             "  QUOTED_KEY: \"val#not-comment\" # trailing after quote\n");
    dsh::compat::CredentialStore cstore(cred_tmp.dir);
    auto p1 = cstore.resolve("PLAIN_KEY");
    CHECK(p1.ok() && p1->has_value() && (*p1)->secret.expose() == "sk-plain-123");
    auto p2 = cstore.resolve("QUOTED_KEY");
    CHECK(p2.ok() && p2->has_value() && (*p2)->secret.expose() == "val#not-comment");

    // 写入端必须拒绝不符合 ^[A-Za-z_][A-Za-z0-9_]*$ 的键名，避免破坏 DSH 解析
    CHECK(!cstore.setRef("ssh:legacy-prod", "val").ok());
    CHECK(!cstore.setRef("ssh_secret_43.153.75.91", "val").ok());
    CHECK(!cstore.setRef("bad-key", "val").ok());
    CHECK(!cstore.setRef("123_BAD", "val").ok());

    CHECK(cstore.setRef("SSH_LEGACY_PROD", "https://u:p@host:8443/v1#frag").ok());
    CHECK(cstore.setRef("CUSTOM_KEY_1", "line1\t\"quoted\"\nline2").ok());
    auto c1 = cstore.resolve("SSH_LEGACY_PROD");
    CHECK(c1.ok() && c1->has_value() && (*c1)->secret.expose() == "https://u:p@host:8443/v1#frag");
    auto c2 = cstore.resolve("CUSTOM_KEY_1");
    CHECK(c2.ok() && c2->has_value() && (*c2)->secret.expose() == "line1\t\"quoted\"\nline2");

    // 历史遗留的非 POSIX 键与空值条目：读取入口统一返回严格错误码，不再宽松跳过；写入也不得改动原文件
    const std::string invalid_doc = "version: 1\nrefs:\n  PLAIN_KEY: sk-plain-123\n  \"ssh:legacy-prod\": \"legacy-val\"\n";
    writeDoc(invalid_doc);
    auto strict = cstore.resolve("PLAIN_KEY");
    CHECK(!strict.ok() && strict.error().code == "CREDENTIALS_DOCUMENT_INVALID");
    CHECK(!strict.ok() && strict.error().message.find("legacy-val") == std::string::npos);
    auto listed = cstore.listManagedRefs();
    CHECK(!listed.ok() && listed.error().code == "CREDENTIALS_DOCUMENT_INVALID");
    CHECK(!cstore.setRef("NEW_KEY", "v").ok());
    CHECK(!cstore.unsetRef("PLAIN_KEY").ok());
    {
      std::ifstream in(doc_path, std::ios::binary);
      std::string unchanged((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      CHECK(unchanged == invalid_doc);
    }

    writeDoc("version: 1\nrefs:\n  PLAIN_KEY: sk-plain-123\n  EMPTY_COMMENTED: # empty scalar\n");
    auto empty_val = cstore.resolve("PLAIN_KEY");
    CHECK(!empty_val.ok() && empty_val.error().code == "CREDENTIALS_DOCUMENT_INVALID");

    // 恢复合法文档后读写重新可用，证明拒绝来自内容校验而非状态污染
    writeDoc("version: 1\nrefs:\n  PLAIN_KEY: sk-plain-123\n");
    auto restored = cstore.resolve("PLAIN_KEY");
    CHECK(restored.ok() && restored->has_value() && (*restored)->secret.expose() == "sk-plain-123");
  }

  // 验证 SshWorld 词法工作区边界与只读沙箱拦截
  auto pool = std::make_shared<dsh::exec::ssh::SshSessionPool>(store);
  dsh::exec::ssh::SshWorld ws_world(pool, "prod-ro", "/srv/prod", dsh::agent::SandboxMode::WorkspaceWrite);
  auto ok_sub = ws_world.resolveWorldPath("logs/app.log", false);
  CHECK(ok_sub.ok() && *ok_sub == "/srv/prod/logs/app.log");
  CHECK(!ws_world.resolveWorldPath("../../etc/shadow", false).ok());

  ws_world.setSandboxMode(dsh::agent::SandboxMode::ReadOnly);
  CHECK(ws_world.resolveWorldPath("logs/app.log", false).ok());
  CHECK(!ws_world.resolveWorldPath("logs/app.log", true).ok());
}

// 辅助：在内存中生成标准 ZIP 归档（支持 Stored=0 与 Deflate=8 压缩，无任何磁盘残留）
struct InMemoryZipBuilder {
  struct Entry {
    std::string name;
    uint16_t method = 0;
    uint32_t crc = 0;
    std::vector<uint8_t> comp_bytes;
    uint32_t uncomp_size = 0;
    uint32_t local_offset = 0;
  };
  std::vector<Entry> entries;

  static void appendLe16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
  }
  static void appendLe32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
  }

  void addFile(std::string name, std::string_view content, bool deflate_compress = true) {
    Entry e;
    e.name = std::move(name);
    e.uncomp_size = static_cast<uint32_t>(content.size());
    e.crc = static_cast<uint32_t>(
        crc32(0L, reinterpret_cast<const Bytef*>(content.data()), static_cast<uInt>(content.size())));
    if (deflate_compress && !content.empty()) {
      e.method = 8;
      z_stream zs{};
      if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
        e.comp_bytes.resize(compressBound(static_cast<uLong>(content.size())) + 32);
        zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(content.data()));
        zs.avail_in = static_cast<uInt>(content.size());
        zs.next_out = e.comp_bytes.data();
        zs.avail_out = static_cast<uInt>(e.comp_bytes.size());
        (void)deflate(&zs, Z_FINISH);
        e.comp_bytes.resize(zs.total_out);
        deflateEnd(&zs);
      }
    } else {
      e.method = 0;
      e.comp_bytes.assign(content.begin(), content.end());
    }
    entries.push_back(std::move(e));
  }

  std::vector<uint8_t> finish() {
    std::vector<uint8_t> out;
    for (auto& e : entries) {
      e.local_offset = static_cast<uint32_t>(out.size());
      appendLe32(out, 0x04034B50u);
      appendLe16(out, 20);
      appendLe16(out, 0);
      appendLe16(out, e.method);
      appendLe16(out, 0);
      appendLe16(out, 0);
      appendLe32(out, e.crc);
      appendLe32(out, static_cast<uint32_t>(e.comp_bytes.size()));
      appendLe32(out, e.uncomp_size);
      appendLe16(out, static_cast<uint16_t>(e.name.size()));
      appendLe16(out, 0);
      out.insert(out.end(), e.name.begin(), e.name.end());
      out.insert(out.end(), e.comp_bytes.begin(), e.comp_bytes.end());
    }

    const uint32_t cd_offset = static_cast<uint32_t>(out.size());
    for (const auto& e : entries) {
      appendLe32(out, 0x02014B50u);
      appendLe16(out, 20);
      appendLe16(out, 20);
      appendLe16(out, 0);
      appendLe16(out, e.method);
      appendLe16(out, 0);
      appendLe16(out, 0);
      appendLe32(out, e.crc);
      appendLe32(out, static_cast<uint32_t>(e.comp_bytes.size()));
      appendLe32(out, e.uncomp_size);
      appendLe16(out, static_cast<uint16_t>(e.name.size()));
      appendLe16(out, 0);
      appendLe16(out, 0);
      appendLe16(out, 0);
      appendLe16(out, 0);
      appendLe32(out, 0);
      appendLe32(out, e.local_offset);
      out.insert(out.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_offset;

    appendLe32(out, 0x06054B50u);
    appendLe16(out, 0);
    appendLe16(out, 0);
    appendLe16(out, static_cast<uint16_t>(entries.size()));
    appendLe16(out, static_cast<uint16_t>(entries.size()));
    appendLe32(out, cd_size);
    appendLe32(out, cd_offset);
    appendLe16(out, 0);
    return out;
  }
};

// 3. OOXML .xlsx 解析器（共享字符串富文本、公式、合并单元格与极端坐标防溢出）测试
void testXlsxReaderParsingAndCoordOverflowGuards() {
  InMemoryZipBuilder zb;
  zb.addFile(
      "xl/workbook.xml",
      R"(<?xml version="1.0" encoding="UTF-8"?>
         <workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
           <sheets>
             <sheet name="季度报表 &amp; 汇总" sheetId="1" r:id="rId1"/>
           </sheets>
         </workbook>)",
      true);
  zb.addFile(
      "xl/_rels/workbook.xml.rels",
      R"(<?xml version="1.0" encoding="UTF-8"?>
         <Relationships>
           <Relationship Id="rId1" Target="worksheets/sheet1.xml"/>
         </Relationships>)",
      false);
  zb.addFile(
      "xl/sharedStrings.xml",
      R"(<?xml version="1.0" encoding="UTF-8"?>
         <sst count="2" uniqueCount="2">
           <si><t>营收（万元）</t></si>
           <si><r><t>DeepSeek </t></r><r><t>Native &lt;C++20&gt;</t></r></si>
         </sst>)",
      true);
  // 同时包含：共享字符串(s)、内联字符串(inlineStr)、布尔(b)、数值与公式、合并区域以及超界畸形坐标（验证安全忽略不溢出）
  zb.addFile(
      "xl/worksheets/sheet1.xml",
      R"(<?xml version="1.0" encoding="UTF-8"?>
         <worksheet>
           <sheetData>
             <row r="1">
               <c r="A1" t="s"><v>0</v></c>
               <c r="B1" t="s"><v>1</v></c>
               <c r="AA1" t="inlineStr"><is><t>Col27</t></is></c>
             </row>
             <row r="2">
               <c r="A2"><v>128.5</v></c>
               <c r="B2" t="b"><v>1</v></c>
               <c r="C2"><f>A2*2</f><v>257</v></c>
             </row>
             <row r="999999999">
               <c r="A999999999"><v>999</v></c>
               <c r="ZZZZZZ1"><v>888</v></c>
             </row>
           </sheetData>
           <mergeCells count="1">
             <mergeCell ref="A1:B1"/>
             <mergeCell ref="A1:ZZZZZZ999999999"/>
           </mergeCells>
         </worksheet>)",
      true);

  const auto xlsx_bytes = zb.finish();
  auto wb_res = dsh::compat::parseXlsxBytes(xlsx_bytes);
  CHECK(wb_res.ok());
  if (wb_res.ok()) {
    CHECK(wb_res->sheets.size() == 1);
    const auto& sh = wb_res->sheets[0];
    CHECK(sh.name == "季度报表 & 汇总");
    CHECK(sh.max_row == 2);
    CHECK(sh.max_col == 27);  // AA 列 = index 26 -> max_col = 27
    CHECK(sh.merges.size() == 1);
    if (!sh.merges.empty()) {
      CHECK(sh.merges[0].r0 == 0 && sh.merges[0].c0 == 0 && sh.merges[0].r1 == 0 && sh.merges[0].c1 == 1);
    }

    auto findCell = [&](int r, int c) -> const dsh::compat::XlsxCell* {
      for (const auto& cell : sh.cells) {
        if (cell.row == r && cell.col == c) return &cell;
      }
      return nullptr;
    };

    const auto* a1 = findCell(0, 0);
    const auto* b1 = findCell(0, 1);
    const auto* aa1 = findCell(0, 26);
    const auto* a2 = findCell(1, 0);
    const auto* b2 = findCell(1, 1);
    const auto* c2 = findCell(1, 2);

    CHECK(a1 && a1->text == "营收（万元）" && !a1->numeric);
    CHECK(b1 && b1->text == "DeepSeek Native <C++20>");
    CHECK(aa1 && aa1->text == "Col27");
    CHECK(a2 && a2->text == "128.5" && a2->numeric);
    CHECK(b2 && b2->text == "TRUE" && !b2->numeric);
    CHECK(c2 && c2->text == "257" && c2->formula == "A2*2" && c2->numeric);
  }

  // 验证损坏的非 ZIP 字节流返回确定性错误
  const uint8_t bad_bytes[] = {'N', 'O', 'T', '_', 'A', '_', 'Z', 'I', 'P'};
  CHECK(!dsh::compat::parseXlsxBytes(bad_bytes).ok());
}

}  // namespace

int main() {
  testSshWorkspaceUriAndPosixPathNormalization();
  testSshHostStoreConfigMergeAndWorldBounds();
  testXlsxReaderParsingAndCoordOverflowGuards();

  if (g_failures == 0) {
    std::cout << "[PASS] All SSH config/path & XLSX reader tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
