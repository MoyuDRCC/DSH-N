#include "base/crypto.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/locks.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "compat/storage_json.h"
#include "compat/zstd_frames.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <chrono>
#include <thread>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                     \
  do {                                                                                  \
    if (!(expr)) {                                                                      \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n'; \
      ++g_failures;                                                                     \
    }                                                                                   \
  } while (0)

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    path = std::filesystem::temp_directory_path() / ("dsh_n_test_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void testPathEncoding() {
  using namespace dsh::compat;
  CHECK(encodeSegment(".") == "~002E");
  CHECK(encodeSegment("..") == "~002E~002E");
  CHECK(encodeSegment("abc-123_4.5") == "abc-123_4.5");
  CHECK(encodeSegment("a/b~c#d") == "a~002Fb~007Ec~0023d");

  // 校验 Windows 盘符、符号转义（# -> ~0023）与中文 Unicode 编码
  CHECK(projectKey("C:\\workspace\\windows\\elcpp") == "--C-workspace-windows-elcpp--");
  CHECK(projectKey("C:\\workspace\\code\\c#\\demoApp") == "--C-workspace-code-c~0023-demoApp--");
  // "任务" = U+4EFB U+52A1
  CHECK(projectKey("C:\\\xE4\xBB\xBB\xE5\x8A\xA1") == "--C-~4EFB~52A1--");

  // 超长路径 251 截断 + --...-- = 255 字节上限
  const std::string long_cwd = "E:\\" + std::string(300, 'x');
  const std::string pk = projectKey(long_cwd);
  CHECK(pk.size() == 255);
  CHECK(pk.starts_with("--") && pk.ends_with("--"));

  LogCompression comp = LogCompression::None;
  CHECK(parseGenerationLogFilename("session.jsonl.zstd", comp) == 0 && comp == LogCompression::Zstd);
  CHECK(parseGenerationLogFilename("session.v4.jsonl.zstd", comp) == 4 && comp == LogCompression::Zstd);
  CHECK(parseGenerationLogFilename("session.v3.jsonl", comp) == 3 && comp == LogCompression::None);
  CHECK(!parseGenerationLogFilename("session.v0.jsonl.zstd", comp).has_value());
  CHECK(!parseGenerationLogFilename("session.v04.jsonl.zstd", comp).has_value());
}

void testDualLockProtocols() {
  using namespace dsh::compat;
  TempDir tmp;

  // Protocol A: FileLock + stale PID takeover
  const auto target = tmp.path / "config.yaml";
  {
    auto lk1 = FileLock::acquire(target, 500);
    CHECK(lk1.ok() && lk1.value().held());
    auto lk2 = FileLock::acquire(target, 80);
    CHECK(!lk2.ok() && lk2.error().domain == dsh::ErrorDomain::LockContention);
  }
  // 模拟一个已死亡 PID (99999999) 的陈旧锁文件
  {
    auto stale = target;
    stale += ".lock";
    std::ofstream out(stale, std::ios::binary);
    out << "99999999\n";
  }
  {
    auto lk3 = FileLock::acquire(target, 1000);
    CHECK(lk3.ok() && lk3.value().held());
  }

  // Protocol B: SessionWriteLease
  const auto sdir = tmp.path / "sessions" / "--proj--" / "sess-1";
  {
    auto lease1 = SessionWriteLease::tryAcquire(sdir);
    CHECK(lease1.ok() && lease1.value().held());
#if defined(_WIN32)
    // Windows 协议硬约束：绝不创建 session.lock 文件
    CHECK(!std::filesystem::exists(sdir / "session.lock"));
#endif
    auto lease2 = SessionWriteLease::tryAcquire(sdir);
    CHECK(!lease2.ok() && lease2.error().code == "SESSION_LOCKED");
  }
  auto lease3 = SessionWriteLease::tryAcquire(sdir);
  CHECK(lease3.ok() && lease3.value().held());
}

void testSessionStoreV4AndRecovery() {
  using namespace dsh::compat;
  TempDir tmp;
  SessionStore store(tmp.path / "sessions");

  SessionHeader hdr;
  hdr.id = "sess-roundtrip-1";
  hdr.created_at_ms = 1730000000000LL;
  hdr.cwd = "C:\\workspace\\dsh-n";
  hdr.is_seeded = false;

  auto handle_res = store.createSession(hdr);
  CHECK(handle_res.ok());
  if (!handle_res) return;

  SessionEvent e0;
  e0.type = "turn/start";
  e0.seq = 0;
  e0.time_ms = 1730000000100LL;
  e0.data = {{"turn", 1}};

  SessionEvent e1;
  e1.type = "user/message";
  e1.seq = 1;
  e1.time_ms = 1730000000200LL;
  e1.surface_op = true;
  e1.data = {{"role", "user"}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", "hello dsh-n"}}})}};

  SessionEvent e2;
  e2.type = "plugin:custom/audit";
  e2.seq = 2;
  e2.time_ms = 1730000000300LL;
  e2.data = {{"note", "preserve me"}};

  SessionEvent e3;
  e3.type = "future/info-event";
  e3.seq = 3;
  e3.time_ms = 1730000000400LL;
  e3.ignorable = true;
  e3.data = {{"k", 123}};

  auto app = handle_res.value().appendEvents({e0, e1, e2, e3});
  CHECK(app.ok());
  const auto log_path = handle_res.value().logPath();
  handle_res.value().close();

  // 快速首帧 Header 列表扫描
  auto list = store.listSessions();
  CHECK(list.ok() && list.value().size() == 1);
  CHECK(list.value()[0].header.id == "sess-roundtrip-1");

  // 完整冷读校验
  auto loaded = store.readSession(log_path);
  CHECK(loaded.ok());
  CHECK(loaded.value().events.size() == 4);
  CHECK(loaded.value().events[1].data["content"][0]["text"] == "hello dsh-n");
  CHECK(loaded.value().events[2].type == "plugin:custom/audit");
  CHECK(loaded.value().events[3].ignorable == true);

  // 模拟断电导致末尾追加半截 Zstd 帧 -> 应恢复前 4 条完整事件并可在写打开时自动截断修复
  {
    std::ofstream append_torn(log_path, std::ios::binary | std::ios::app);
    const unsigned char junk[10] = {0x28, 0xB5, 0x2F, 0xFD, 0x04, 0x58, 0x00, 0x11, 0x22, 0x33};
    append_torn.write(reinterpret_cast<const char*>(junk), sizeof(junk));
  }
  auto recovered = store.readSession(log_path);
  CHECK(recovered.ok());
  CHECK(recovered.value().had_torn_tail);
  CHECK(recovered.value().events.size() == 4);

  auto reopened = store.openForWrite(log_path);
  CHECK(reopened.ok());
  SessionEvent e4;
  e4.type = "turn/end";
  e4.seq = 4;
  e4.time_ms = 1730000000500LL;
  e4.data = {{"turn", 1}, {"reason", {{"kind", "completed"}}}};
  CHECK(reopened.value().appendEvents({e4}).ok());
  reopened.value().close();

  auto after_repair = store.readSession(log_path);
  CHECK(after_repair.ok() && !after_repair.value().had_torn_tail && after_repair.value().events.size() == 5);

  // Fail-Closed 校验：v5 未来版本必须返回 SESSION_FORMAT_UNSUPPORTED
  auto v5 = SessionStore::parseHeaderLine(
      R"({"type":"session","version":5,"id":"x","createdAt":1,"isSeeded":false,"delegationDepth":0})");
  CHECK(!v5.ok() && v5.error().code == "SESSION_FORMAT_UNSUPPORTED");

  // Fail-Closed 校验：非 ignorable 未知必需事件必须拒绝
  auto bad_ev = SessionStore::parseEventLine(
      R"({"type":"unknown/required","seq":0,"time":1,"data":{}})", 4);
  CHECK(!bad_ev.ok() && bad_ev.error().code == "UNKNOWN_REQUIRED_EVENT");

  // Fork seed 校验
  auto seed = SessionStore::buildForkSeed(after_repair.value().events, 2, 1730000000999LL);
  CHECK(seed.size() == 3);
  CHECK(seed[2].type == "session/end-seed" && seed[2].data["inherited"] == true);
  CHECK(seed[2].time_ms == 1730000000200LL);

  // 持久化 identity / 通知合并 / revision 快照
  {
    SessionStore other(tmp.path / "sessions");
    CHECK(store.persistenceId() == other.persistenceId());
    CHECK(store.persistenceId().starts_with("[\"jsonl\","));
    auto missing = store.statSession("does-not-exist");
    CHECK(missing.ok() && !missing.value().has_value());
  }
  {
    SessionStore ns(tmp.path / "notify-sessions");
    std::mutex batch_mu;
    std::vector<std::vector<std::string>> batches;
    int good_calls = 0;
    auto sub = ns.subscribeFlushed([&](const std::vector<std::string>& ids) {
      std::scoped_lock lk(batch_mu);
      batches.push_back(ids);
    });
    auto throwing = ns.subscribeFlushed([&](const std::vector<std::string>&) { throw std::runtime_error("boom"); });
    auto good = ns.subscribeFlushed([&](const std::vector<std::string>&) { ++good_calls; });

    SessionHeader h;
    h.id = "sess-notify-1";
    h.cwd = "C:\\workspace\\notify";
    auto created = ns.createSession(h);
    CHECK(created.ok());
    if (created) {
      auto handle = std::move(created.value());
      ns.drainFlushed();  // 立即派发创建通知
      { std::scoped_lock lk(batch_mu); CHECK(batches.size() == 1 && batches[0] == std::vector<std::string>{"sess-notify-1"}); }
      CHECK(good_calls == 1);
      auto snap1 = ns.statSession("sess-notify-1");
      CHECK(snap1.ok() && snap1.value().has_value());
      const std::string rev1 = snap1.ok() && snap1.value() ? snap1.value()->revision : std::string();
      CHECK(!rev1.empty());
      SessionEvent ev;
      ev.type = "turn/start";
      ev.seq = 0;
      ev.time_ms = 1730000001000LL;
      ev.data = {{"turn", 1}};
      CHECK(handle.appendEvents({ev}).ok());
      auto snap2 = ns.statSession("sess-notify-1");
      CHECK(snap2.ok() && snap2.value().has_value());
      if (snap2.ok() && snap2.value()) {
        CHECK(snap2.value()->revision != rev1);
        CHECK(snap2.value()->size_bytes > snap1.value()->size_bytes);
      }
      ns.drainFlushed();
      { std::scoped_lock lk(batch_mu); CHECK(batches.size() == 2); }
      // 同一 200ms 窗口内连续变更按会话去重，只派发一次
      SessionEvent ev1 = ev; ev1.type = "turn/end"; ev1.seq = 1;
      ev1.data = {{"turn", 1}, {"reason", {{"kind", "completed"}}}};
      SessionEvent ev2 = ev; ev2.seq = 2; ev2.time_ms = 1730000001100LL; ev2.data = {{"turn", 2}};
      CHECK(handle.appendEvents({ev1}).ok());
      CHECK(handle.appendEvents({ev2}).ok());
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      { std::scoped_lock lk(batch_mu); CHECK(batches.size() == 3 && batches.back().size() == 1); }
      handle.close();
    }
    good.reset();
    throwing.reset();
    sub.reset();
    SessionHeader h2 = h;
    h2.id = "sess-notify-2";
    auto c2 = ns.createSession(h2);
    CHECK(c2.ok());
    if (c2) c2.value().close();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    { std::scoped_lock lk(batch_mu); CHECK(batches.size() == 3); }  // 已退订后不再收到通知
    auto snaps = ns.listSessionSnapshots();
    CHECK(snaps.ok() && snaps.value().size() == 2);
    if (snaps.ok() && snaps.value().size() == 2) {
      bool has1 = false, has2 = false;
      for (const auto& s : snaps.value()) {
        if (s.header.id == "sess-notify-1") has1 = true;
        if (s.header.id == "sess-notify-2") has2 = true;
        CHECK(!s.revision.empty());
      }
      CHECK(has1 && has2);
    }
  }

  // 永久删除预留：占用互斥、跨进程租约冲突、原子改名与残留清理
  {
    SessionHeader dh;
    dh.id = "del-res-root";
    dh.cwd = "C:\\workspace\\del";
    dh.created_at_ms = 1730000002000LL;
    auto created = store.createSession(dh);
    CHECK(created.ok());
    std::filesystem::path ddir;
    if (created) {
      ddir = created.value().logPath().parent_path();
      created.value().close();
    }
    auto held = store.reserveDeletion("del-res-root");
    CHECK(held.ok());
    if (held) {
      auto while_held = store.createSession(dh);
      CHECK(!while_held.ok() && while_held.error().code == "SESSION_ALREADY_OWNED" && while_held.error().retryable);
      auto again_res = store.reserveDeletion("del-res-root");
      CHECK(!again_res.ok() && again_res.error().code == "SESSION_ALREADY_OWNED" && again_res.error().retryable);
      CHECK(held.value().deleteHistory().ok());
      CHECK(!held.value().valid());
      auto again_del = held.value().deleteHistory();
      CHECK(!again_del.ok() && again_del.error().code == "SESSION_DELETION_RESERVATION_ENDED");
      auto gone = store.statSession("del-res-root");
      CHECK(gone.ok() && !gone.value().has_value());
      CHECK(!store.findSessionById("del-res-root").has_value());
      CHECK(!std::filesystem::exists(ddir));
      bool residue = false;
      if (ddir.has_parent_path() && std::filesystem::exists(ddir.parent_path())) {
        for (const auto& e : std::filesystem::directory_iterator(ddir.parent_path())) {
          if (e.path().filename().string().find("~deleting-") != std::string::npos) residue = true;
        }
      }
      CHECK(!residue);
    }
  }
  {
    SessionHeader dh;
    dh.id = "del-writer";
    dh.cwd = "C:\\workspace\\del";
    dh.created_at_ms = 1730000003000LL;
    auto created = store.createSession(dh);
    CHECK(created.ok());
    if (created) {
      auto busy = store.reserveDeletion("del-writer");
      CHECK(!busy.ok() && busy.error().code == "SESSION_ALREADY_OWNED" && busy.error().retryable);
      const auto sdir = created.value().logPath().parent_path();
      created.value().close();
      auto lease = SessionWriteLease::tryAcquire(sdir);
      CHECK(lease.ok());
      auto locked = store.reserveDeletion("del-writer");
      CHECK(!locked.ok() && locked.error().code == "SESSION_ALREADY_OWNED" && !locked.error().retryable);
      if (lease) lease.value().release();
      auto res = store.reserveDeletion("del-writer");
      CHECK(res.ok());
      if (res) CHECK(res.value().deleteHistory().ok());
    }
  }
  {
    auto ghost = store.reserveDeletion("del-ghost");
    CHECK(ghost.ok());
    SessionHeader gh;
    gh.id = "del-ghost";
    gh.cwd = "C:\\workspace\\del";
    auto blocked = store.createSession(gh);
    CHECK(!blocked.ok() && blocked.error().code == "SESSION_ALREADY_OWNED" && blocked.error().retryable);
    if (ghost) {
      ghost.value().release();
      CHECK(!ghost.value().valid());
    }
    auto allowed = store.createSession(gh);
    CHECK(allowed.ok());
    if (allowed) allowed.value().close();
    auto ghost2 = store.reserveDeletion("del-ghost");
    CHECK(ghost2.ok());
    if (ghost2) CHECK(ghost2.value().deleteHistory().ok());
  }
}

void testWorkspaceStorageAndCredentials() {
  using namespace dsh::compat;
  TempDir tmp;

  // WorkspaceStore (storage-json single envelope)
  WorkspaceStore ws(tmp.path / "storages");
  WorkspaceSnapshot snap;
  snap.initialized = true;
  snap.default_workspace_id = "ws-1";
  snap.workspace_ids = {"ws-1"};
  snap.pinned_session_ids = {"s-1"};
  WorkspaceRecord rec;
  rec.id = "ws-1";
  rec.path = "C:\\workspace\\dsh-n";
  rec.title = "DSH-N";
  rec.session_ids = {"s-1", "s-2"};
  rec.created_at_ms = 1000;
  rec.updated_at_ms = 2000;
  snap.workspaces["ws-1"] = rec;
  CHECK(ws.save(snap).ok());

  auto loaded_ws = ws.load();
  CHECK(loaded_ws.ok());
  CHECK(loaded_ws.value().initialized);
  CHECK(loaded_ws.value().workspaces.at("ws-1").title == "DSH-N");
  CHECK(loaded_ws.value().workspaces.at("ws-1").created_at_ms == 1000);
  CHECK(loaded_ws.value().workspaces.at("ws-1").updated_at_ms == 2000);
  CHECK(loaded_ws.value().pinned_session_ids.size() == 1);

  // 验证磁盘 workspace.json 中 createdAt/updatedAt 为 ISO-8601 字符串且空 defaultWorkspaceId 被省略
  {
    std::ifstream ws_in(tmp.path / "storages" / "workspace.json");
    auto raw_ws = nlohmann::json::parse(ws_in);
    ws_in.close();
    CHECK(raw_ws["tables"]["workspaces"]["ws-1"]["createdAt"].is_string());
    CHECK(raw_ws["tables"]["workspaces"]["ws-1"]["createdAt"] == "1970-01-01T00:00:01.000Z");

    WorkspaceSnapshot empty_def = snap;
    empty_def.default_workspace_id.reset();
    CHECK(ws.save(empty_def).ok());
    std::ifstream ws_in2(tmp.path / "storages" / "workspace.json");
    auto raw_ws2 = nlohmann::json::parse(ws_in2);
    ws_in2.close();
    CHECK(!raw_ws2["global"].contains("defaultWorkspaceId"));
  }

  // 验证 updateCachedSessionTitle 无损合并保留 headSeq / turnOutline 字段
  {
    const auto pc_file = tmp.path / "storages" / "session_projcache" / "sessions" / "s-merge.json";
    std::filesystem::create_directories(pc_file.parent_path());
    {
      std::ofstream out(pc_file);
      out << R"({"version":7,"record":{"identity":{"formatVersion":4,"createdAt":1700000000000,"isSeeded":false,"inheritedEventCount":0},"rows":{"headSeq":{"ver":1,"seq":42,"val":42},"title":{"ver":1,"seq":42,"val":"Old"}}}})";
    }
    CHECK(ws.updateCachedSessionTitle("s-merge", "New Title").ok());
    CHECK(ws.readCachedSessionTitle("s-merge") == "New Title");
    std::ifstream in(pc_file);
    auto merged = nlohmann::json::parse(in);
    CHECK(merged["record"]["rows"]["headSeq"]["val"] == 42);
  }

  // per-record 损坏容错
  const auto bad_rec = tmp.path / "storages" / "session_projcache" / "entries" / "corrupt.json";
  std::filesystem::create_directories(bad_rec.parent_path());
  { std::ofstream out(bad_rec); out << "{broken json"; }
  CHECK(!ws.readCachedSessionTitle("corrupt").has_value());

  // CredentialStore 4 层优先级与保留注释写回
  const auto proj = tmp.path / "proj";
  std::filesystem::create_directories(proj);
  { std::ofstream out(tmp.path / ".env"); out << "MY_KEY=from_home_dotenv\nHOME_ONLY=h1\n"; }
  { std::ofstream out(proj / ".env"); out << "MY_KEY=from_proj_dotenv\n"; }

  CredentialStore cs(tmp.path, proj);
  auto r1 = cs.resolve("MY_KEY");
  CHECK(r1.ok() && r1.value().has_value());
  CHECK(r1.value()->source == CredentialSource::ProjectDotEnv);
  CHECK(r1.value()->secret.expose() == "from_proj_dotenv");

  auto r_home = cs.resolve("HOME_ONLY");
  CHECK(r_home.ok() && r_home.value().has_value() && r_home.value()->source == CredentialSource::HomeDotEnv);

  // 写入 .credentials.yaml 应压过 .env 并保留注释
  CHECK(cs.setRef("MY_KEY", "from_managed_yaml").ok());
  auto r2 = cs.resolve("MY_KEY");
  CHECK(r2.ok() && r2.value().has_value());
  CHECK(r2.value()->source == CredentialSource::ManagedFile);
  CHECK(r2.value()->secret.expose() == "from_managed_yaml");

  // ConfigStore + Attachments + Skills + AGENTS.md
  ConfigStore cfg_store(tmp.path);
  NativeUiConfig cfg;
  cfg.default_model = "deepseek-flash";
  cfg.font_size = "16";
  cfg.code_font_size = 13;
  cfg.terminal_font_size = 15;
  cfg.text_font_family = "Inter, Microsoft YaHei";
  cfg.code_font_family = "JetBrains Mono, Consolas";
  cfg.terminal_font_family = "Cascadia Mono";
  cfg.busy_enter_behavior = "steer";
  cfg.link_opening = "new-tab";
  cfg.action_cards_enabled = false;
  cfg.session_log_upload_enabled = true;
  cfg.default_permission_mode = "read-only";
  cfg.update_channel = "nightly";
  cfg.custom_shortcuts["shortcuts.open"] = "Ctrl+Shift+/";
  cfg.custom_shortcuts["dock.openBrowser"] = "";
  cfg.deepseek_retry_policy.mode = "normal";
  cfg.deepseek_retry_policy.max_retries = 6;
  cfg.deepseek_retry_policy.retryable_codes = {"RATE_LIMIT", "SERVER", "QUOTA"};
  cfg.deepseek_retry_policy.initial_delay_ms = 300;
  cfg.deepseek_retry_policy.max_delay_ms = 9000;
  cfg.deepseek_retry_policy.jitter_ratio = 0.2;
  ModelRouteProfile gem_p;
  gem_p.provider_id = "my-gemini";
  gem_p.display_name = "My Gemini";
  gem_p.protocol = "google-generative-ai";
  gem_p.base_url = "https://generativelanguage.googleapis.com/v1beta";
  gem_p.api_key_env = "MY_GEMINI_API_KEY";
  gem_p.retry_policy.mode = "always";
  gem_p.retry_policy.initial_delay_ms = 400;
  gem_p.retry_policy.max_delay_ms = 8000;
  gem_p.retry_policy.jitter_ratio = 0.15;
  ModelDefinition gm;
  gm.id = "gemini-2.5-pro";
  gm.name = "Gemini 2.5 Pro";
  gm.context_window = 1'048'576;
  gm.max_tokens = 65'536;
  gm.input_modalities = {"text", "image"};
  gm.has_reasoning_efforts = true;
  gm.reasoning_efforts = {{"low", "low"}, {"high", "high"}};
  gem_p.models.push_back(gm);
  cfg.custom_providers.push_back(gem_p);
  CHECK(cfg_store.save(cfg).ok());
  auto cfg2 = cfg_store.load();
  CHECK(cfg2.ok() && cfg2.value().default_model == "deepseek-flash");
  CHECK(cfg2.value().font_size == "16");
  CHECK(cfg2.value().code_font_size == 13);
  CHECK(cfg2.value().terminal_font_size == 15);
  CHECK(cfg2.value().text_font_family == "Inter, Microsoft YaHei");
  CHECK(cfg2.value().code_font_family == "JetBrains Mono, Consolas");
  CHECK(cfg2.value().terminal_font_family == "Cascadia Mono");
  CHECK(cfg2.value().busy_enter_behavior == "steer");
  CHECK(cfg2.value().link_opening == "new-tab");
  CHECK(!cfg2.value().action_cards_enabled);
  CHECK(cfg2.value().session_log_upload_enabled);
  CHECK(cfg2.value().update_channel == "nightly");
  CHECK(cfg2.value().custom_shortcuts.at("shortcuts.open") == "Ctrl+Shift+/");
  CHECK(cfg2.value().custom_shortcuts.at("dock.openBrowser").empty());
  CHECK(cfg2.value().deepseek_retry_policy.mode == "normal");
  CHECK(cfg2.value().deepseek_retry_policy.max_retries == 6);
  CHECK(cfg2.value().deepseek_retry_policy.retryable_codes.size() == 3);
  CHECK(cfg2.value().custom_providers.size() == 1);
  CHECK(cfg2.value().custom_providers[0].protocol == "google-generative-ai");
  CHECK(cfg2.value().custom_providers[0].retry_policy.mode == "always");
  CHECK(cfg2.value().custom_providers[0].models.size() == 1);
  CHECK(cfg2.value().custom_providers[0].models[0].has_reasoning_efforts);
  CHECK(cfg2.value().custom_providers[0].models[0].reasoning_efforts.size() == 2);

  // 验证双层单一事实来源：共享配置仅落盘 cordis.patch.yml，dsh-native/config.json 不重复囤积共享键
  {
    const auto patch_path = tmp.path / "profiles" / "desktop" / "cordis.patch.yml";
    CHECK(std::filesystem::exists(patch_path));
    std::ifstream pin(patch_path, std::ios::binary);
    std::ostringstream pss;
    pss << pin.rdbuf();
    const std::string patch_txt = pss.str();
    // 验证新建 llm-deepseek 与 permission 段包名及 3 档 presets 一致
    CHECK(patch_txt.find("@deepseek-ai/dsh-llm-deepseek-api-key") != std::string::npos);
    CHECK(patch_txt.find("defaultPreset: read-only") != std::string::npos);
    CHECK(patch_txt.find("presets:") != std::string::npos);
    CHECK(patch_txt.find("danger-full-access:") != std::string::npos);

    CHECK(patch_txt.find("fontSize: 16") != std::string::npos);

    std::ifstream nin(tmp.path / "dsh-native" / "config.json", std::ios::binary);
    CHECK(nin.is_open());
    const auto nj = nlohmann::json::parse(nin);
    CHECK(!nj.contains("customProviders"));
    CHECK(!nj.contains("mcpServers"));
    CHECK(!nj.contains("deepseekRetryPolicy"));
    CHECK(!nj.contains("themePreference"));
    CHECK(!nj.contains("defaultModel"));
    CHECK(!nj.contains("actionCardsEnabled"));
    CHECK(!nj.contains("fontSize"));
  }

  AttachmentStore att(tmp.path);
  const std::string blob = "fake-png-bytes";
  auto hash = att.putBytes(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(blob.data()), blob.size()));
  CHECK(hash.ok() && hash.value().size() == 64);
  auto got = att.getBytes(hash.value());
  CHECK(got.ok() && got.value().size() == blob.size());

  const auto sub = proj / "sub";
  std::filesystem::create_directories(sub);
  { std::ofstream out(proj / "AGENTS.md"); out << "root rules"; }
  { std::ofstream out(sub / "AGENTS.md"); out << "sub rules"; }
  auto instr = discoverAgentsInstructions(proj, sub);
  CHECK(instr.size() == 2 && instr[0].content == "root rules" && instr[1].content == "sub rules");
}

void testLoneSurrogateAndStreamingScan() {
  using namespace dsh::compat;
  TempDir tmp;
  SessionStore ss(tmp.path / "sessions");

  // 复现 V8 .slice(0, 300) 截断半个 Emoji 代理对产生孤立 \udab9 的真实历史日志场景
  const auto ws_dir = tmp.path / "sessions" / projectKey("C:\\workspace\\LongPathTest") / "session-lone-surrogate";
  std::filesystem::create_directories(ws_dir);
  const auto log_path = ws_dir / "session.jsonl.zstd";

  const std::string hdr_line =
      R"({"type":"session","version":4,"id":"session-lone-surrogate","createdAt":1730000000000,"isSeeded":false,"delegationDepth":0,"cwd":"C:\\workspace\\LongPathTest"})" "\n";
  const std::string ev1_line =
      R"({"type":"user/message","seq":0,"time":1730000001000,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"truncated surrogate tail \udab9 end"}]}})" "\n";
  const std::string ev2_line =
      R"({"type":"assistant/message","seq":1,"time":1730000002000,"surfaceOp":"append","data":{"message":{"role":"assistant","content":[{"type":"text","text":"paired emoji \ud83d\ude80 ok"}]}}})" "\n";

  auto f0 = compressZstdFrame(hdr_line);
  auto f1 = compressZstdFrame(ev1_line + ev2_line);
  CHECK(f0.ok() && f1.ok());
  {
    std::ofstream ofs(log_path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(f0.value().data()), static_cast<std::streamsize>(f0.value().size()));
    ofs.write(reinterpret_cast<const char*>(f1.value().data()), static_cast<std::streamsize>(f1.value().size()));
  }

  auto loaded = ss.readSession(log_path);
  CHECK(loaded.ok());
  if (loaded.ok()) {
    CHECK(loaded.value().events.size() == 2);
  }

  std::vector<uint64_t> scanned_seqs;
  auto scanned = ss.scanSession(log_path, [&](SessionEvent&& ev) {
    scanned_seqs.push_back(ev.seq);
    return true;
  });
  CHECK(scanned.ok());
  CHECK(scanned_seqs.size() == 2 && scanned_seqs[0] == 0 && scanned_seqs[1] == 1);

  const std::string title = ss.readTitlePreview(log_path);
  CHECK(!title.empty());
}

void testUtf8CodePointSliceAndImageMetadata() {
  using namespace dsh;
  // 1) Unicode 码点安全切分（含 3 字节中文与 4 字节 Emoji 代理对）
  const std::string mixed = "你好🚀世界ABC🎉尾";
  CHECK(utf::countCodePoints(mixed) == 10);
  const auto sliced = utf::sliceHeadTailByCodePoints(mixed, 3, 2);
  CHECK(utf::isValidUtf8(sliced.head) && utf::isValidUtf8(sliced.tail));
  CHECK(sliced.total_codepoints == 10);
  CHECK(sliced.omitted_codepoints == 5);
  CHECK(sliced.head == "你好🚀");
  CHECK(sliced.tail == "🎉尾");

  const auto full = utf::sliceHeadTailByCodePoints(mixed, 6, 5);
  CHECK(full.omitted_codepoints == 0 && full.head == mixed && full.tail.empty());

  // 2) PNG / GIF / JPEG / WebP 头部真实宽高与字节数提取
  const uint8_t png_hdr[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
      0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',
      0x00, 0x00, 0x02, 0x80,  // width = 640
      0x00, 0x00, 0x01, 0xE0,  // height = 480
      0x08, 0x06, 0x00, 0x00, 0x00};
  auto png_meta = compat::inspectImageBytes(png_hdr);
  CHECK(png_meta.has_value() && png_meta->media_type == "image/png" &&
        png_meta->width == 640 && png_meta->height == 480 &&
        png_meta->bytes == static_cast<int64_t>(sizeof(png_hdr)));

  const uint8_t gif_hdr[] = {'G', 'I', 'F', '8', '9', 'a', 0x40, 0x01, 0xF0, 0x00};
  auto gif_meta = compat::inspectImageBytes(gif_hdr);
  CHECK(gif_meta.has_value() && gif_meta->media_type == "image/gif" &&
        gif_meta->width == 320 && gif_meta->height == 240);

  const uint8_t jpg_hdr[] = {
      0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00,
      0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x03, 0x00, 0x04, 0x00, 0x03, 0x01, 0x11, 0x00};
  auto jpg_meta = compat::inspectImageBytes(jpg_hdr);
  CHECK(jpg_meta.has_value() && jpg_meta->media_type == "image/jpeg" &&
        jpg_meta->width == 1024 && jpg_meta->height == 768);

  const uint8_t webp_hdr[] = {
      'R', 'I', 'F', 'F', 0x20, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P',
      'V', 'P', '8', 'X', 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0xFF, 0x00, 0x00, 0x7F, 0x00, 0x00};  // (255+1)=256, (127+1)=128
  auto webp_meta = compat::inspectImageBytes(webp_hdr);
  CHECK(webp_meta.has_value() && webp_meta->media_type == "image/webp" &&
        webp_meta->width == 256 && webp_meta->height == 128);

  // 3) 4 层技能去重优先级与 .git 祖先链 CLAUDE.md / AGENTS.local.md 发现
  TempDir tmp;
  const auto home = tmp.path / "user_home";
  const auto dsh_home = home / ".dsh";
  const auto repo = tmp.path / "repo";
  const auto sub_ws = repo / "packages" / "app";
  std::filesystem::create_directories(dsh_home / "skills" / "deploy");
  std::filesystem::create_directories(home / ".agents" / "skills" / "deploy");
  std::filesystem::create_directories(home / ".agents" / "skills" / "global-only");
  std::filesystem::create_directories(sub_ws / ".dsh" / "skills" / "deploy");
  std::filesystem::create_directories(repo / ".git");

  { std::ofstream(dsh_home / "skills" / "deploy" / "SKILL.md") << "---\nname: deploy\ndescription: from-dsh-home\n---\n"; }
  { std::ofstream(home / ".agents" / "skills" / "deploy" / "SKILL.md") << "---\nname: deploy\ndescription: from-user-agents\n---\n"; }
  { std::ofstream(home / ".agents" / "skills" / "global-only" / "SKILL.md") << "---\nname: global-only\ndescription: from-user-agents\n---\n"; }
  { std::ofstream(sub_ws / ".dsh" / "skills" / "deploy" / "SKILL.md") << "---\nname: deploy\ndescription: from-workspace-dsh\n---\n"; }

  const auto skills = compat::discoverSkills(dsh_home, sub_ws);
  CHECK(skills.size() == 2);
  if (skills.size() == 2) {
    CHECK(skills[0].name == "deploy" && skills[0].description == "from-workspace-dsh");
    CHECK(skills[1].name == "global-only");
  }

  { std::ofstream(dsh_home / "AGENTS.md") << "global-dsh"; }
  { std::ofstream(repo / "CLAUDE.md") << "repo-claude"; }
  { std::ofstream(sub_ws / "AGENTS.local.md") << "local-app"; }
  const auto instr = compat::discoverAgentsInstructions(sub_ws, sub_ws, 65536, dsh_home);
  CHECK(instr.size() == 3);
  if (instr.size() == 3) {
    CHECK(instr[0].content == "global-dsh");
    CHECK(instr[1].content == "repo-claude");
    CHECK(instr[2].content == "local-app");
  }
}

// 验证有界流式 Zstd/纯文本文件扫描：显式 max_bytes 截止、崩溃残缺尾帧检测及 >256 KiB 超长纯文本行
void testBoundedFileStreamScanEdgeCases() {
  using namespace dsh::compat;
  TempDir tmp;
  SessionStore store(tmp.path);
  SessionHeader hdr;
  hdr.id = "stream-edge";
  hdr.created_at_ms = 1700000000000LL;
  hdr.cwd = tmp.path.string();
  auto hres = store.createSession(hdr);
  CHECK(hres.ok());
  if (!hres) return;
  auto handle = std::move(hres.value());
  const auto log_path = handle.logPath();

  // 写入多帧 Zstd 日志并记录中途文件字节边界
  uint64_t mid_bytes = 0;
  SessionSeq mid_next_seq = 0;
  for (int i = 0; i < 16; ++i) {
    SessionEvent ev;
    ev.type = "user/message";
    ev.seq = handle.nextSeq();
    ev.time_ms = 1700000000000LL + i;
    ev.surface_op = true;
    ev.data = {{"message", {{"role", "user"}, {"content", {{{"type", "text"}, {"text", std::string(10 * 1024, static_cast<char>('a' + (i % 26)))}}}}}}};
    CHECK(handle.appendEvents({std::move(ev)}).ok());
    if (i == 7) {
      mid_bytes = std::filesystem::file_size(log_path);
      mid_next_seq = handle.nextSeq();
    }
  }

  // 显式 max_bytes 截止：必须只扫到 mid_next_seq 且 seq 严格连续
  SessionSeq mid_seen = 0;
  auto mid_scan = store.scanSessionIndexed(
      log_path,
      [&](const SessionEventEnvelope& env, std::string_view, uint32_t, int) -> bool {
        if (env.seq != mid_seen) return false;
        ++mid_seen;
        return true;
      },
      mid_bytes);
  CHECK(mid_scan.ok() && mid_seen == mid_next_seq);

  // 追加崩溃残缺尾帧字节：有效前缀帧完整可读且 has_torn_tail 置位
  const auto trunc_dir = log_path.parent_path().parent_path() / "trunc-edge";
  std::filesystem::create_directories(trunc_dir);
  const auto trunc_path = trunc_dir / "session.v4.jsonl.zstd";
  std::filesystem::copy_file(log_path, trunc_path, std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream ofs(trunc_path, std::ios::binary | std::ios::app);
    const char partial_magic[6] = {'\x28', '\xB5', '\x2F', '\xFD', '\x24', '\x00'};
    ofs.write(partial_magic, sizeof(partial_magic));
  }
  auto torn = forEachZstdFileFrameWithSpan(toNativeLongPath(trunc_path), nullptr);
  CHECK(torn.ok() && torn.value().has_torn_tail);
  SessionSeq trunc_seen = 0;
  auto trunc_scan = store.scanSessionIndexed(
      trunc_path,
      [&](const SessionEventEnvelope&, std::string_view, uint32_t, int) -> bool {
        ++trunc_seen;
        return true;
      });
  CHECK(trunc_scan.ok() && trunc_seen == handle.nextSeq());

  // 纯文本 .jsonl 超过 256 KiB 单行流式读取
  const auto plain_dir = log_path.parent_path().parent_path() / "plain-edge";
  std::filesystem::create_directories(plain_dir);
  const auto plain_path = plain_dir / "session.v4.jsonl";
  {
    std::ofstream ofs(plain_path, std::ios::binary | std::ios::trunc);
    ofs << "{\"type\":\"session\",\"version\":4,\"id\":\"plain-edge\",\"createdAt\":1700000000000}\n";
    ofs << "{\"type\":\"user/message\",\"seq\":0,\"ts\":1,\"surfaceOp\":true,\"data\":{\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\""
        << std::string(300 * 1024, 'P') << "\"}]}}}\n";
    ofs << "{\"type\":\"assistant/message\",\"seq\":1,\"ts\":2,\"surfaceOp\":true,\"data\":{\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}}}\n";
  }
  SessionSeq plain_seen = 0;
  auto plain_scan = store.scanSessionIndexed(
      plain_path,
      [&](const SessionEventEnvelope& env, std::string_view, uint32_t, int) -> bool {
        if (env.seq != plain_seen) return false;
        ++plain_seen;
        return true;
      });
  CHECK(plain_scan.ok() && plain_seen == 2);
}

void testSessionForkParentSource() {
  using namespace dsh::compat;
  TempDir tmp;
  SessionStore fk(tmp.path / "fork-sessions");
  const std::string cwd = "C:\\workspace\\fork";
  auto make_hdr = [&](const std::string& id, bool seeded) {
    SessionHeader h;
    h.id = id;
    h.cwd = cwd;
    h.created_at_ms = 1730000010000LL;
    h.is_seeded = seeded;
    return h;
  };
  auto ev = [](std::string_view type, SessionSeq seq, int64_t time_ms) {
    SessionEvent e;
    e.type = std::string(type);
    e.seq = seq;
    e.time_ms = time_ms;
    if (type == "turn/start") e.data = {{"turn", 1}};
    else if (type == "turn/end") e.data = {{"turn", 1}, {"reason", {{"kind", "completed"}}}};
    else if (type == "session/end-seed") e.data = {{"inherited", true}};
    else if (type == "session/title") e.data = {{"title", "Parent"}};
    return e;
  };
  auto parent_hdr = make_hdr("fork-parent", false);
  std::filesystem::path parent_log;
  {
    auto ph = fk.createSession(parent_hdr);
    CHECK(ph.ok());
    if (!ph) return;
    parent_log = ph.value().logPath();
    CHECK(ph.value().appendEvents({ev("turn/start", 0, 1730000010100LL),
                                   ev("session/title", 1, 1730000010200LL),
                                   ev("turn/end", 2, 1730000010300LL)}).ok());
    ph.value().close();
  }
  const auto parent_bytes = std::filesystem::file_size(parent_log);
  auto check_no_dir = [&](const std::string& id) {
    const auto dir = sessionDir(fk.root(), std::optional<std::string>(cwd), id);
    CHECK(!std::filesystem::exists(dir));
  };
  {
    SessionForkParentSource src;
    src.session_id = "fork-parent";
    src.end_seq = 2;
    src.continuation = {ev("session/end-seed", 2, 1730000010200LL),
                        ev("turn/end", 3, 1730000010400LL)};
    SessionCreateOptions opts;
    opts.inherited_event_count = 2;
    opts.parent_source = src;
    auto created = fk.createSession(make_hdr("fork-child-ok", true), {}, opts);
    CHECK(created.ok());
    if (created) {
      CHECK(created.value().nextSeq() == 4);
      CHECK(created.value().header().is_seeded);
      SessionEvent own = ev("turn/start", 4, 1730000010500LL);
      CHECK(created.value().appendEvents({own}).ok());
      const auto child_log = created.value().logPath();
      created.value().close();
      auto loaded = fk.readSession(child_log);
      CHECK(loaded.ok());
      if (loaded) {
        CHECK(loaded.value().events.size() == 5);
        CHECK(loaded.value().inherited_event_count == 2);
        CHECK(loaded.value().events[0].type == "turn/start");
        CHECK(loaded.value().events[1].type == "session/title");
        CHECK(loaded.value().events[2].type == "session/end-seed");
        CHECK(loaded.value().events[2].data.value("inherited", false));
        CHECK(loaded.value().events[2].time_ms == 1730000010200LL);
        CHECK(loaded.value().events[3].type == "turn/end" && loaded.value().events[3].seq == 3);
        CHECK(loaded.value().events[4].type == "turn/start" && loaded.value().events[4].seq == 4);
      }
    }
    auto parent_after = fk.readSession(parent_log);
    CHECK(parent_after.ok() && parent_after.value().events.size() == 3);
    CHECK(std::filesystem::file_size(parent_log) == parent_bytes);
  }
  {
    SessionForkParentSource src;
    src.session_id = "fork-parent";
    src.end_seq = 2;
    src.continuation = {ev("session/end-seed", 2, 1730000010200LL),
                        ev("turn/end", 3, 1730000010400LL)};
    SessionCreateOptions opts;
    opts.inherited_event_count = 1;
    opts.parent_source = src;
    auto mismatch = fk.createSession(make_hdr("fork-bad-count", true), {}, opts);
    CHECK(!mismatch.ok() && mismatch.error().code == "SESSION_FORK_INHERITED_COUNT_MISMATCH");
    check_no_dir("fork-bad-count");
  }
  {
    SessionForkParentSource src;
    src.session_id = "fork-parent";
    src.end_seq = 2;
    src.continuation = {ev("session/end-seed", 3, 1730000010200LL)};
    SessionCreateOptions opts;
    opts.inherited_event_count = 2;
    opts.parent_source = src;
    auto gap = fk.createSession(make_hdr("fork-gap", true), {}, opts);
    CHECK(!gap.ok() && gap.error().code == "NON_CONTIGUOUS_SEQ");
    check_no_dir("fork-gap");
  }
  {
    SessionForkParentSource src;
    src.session_id = "fork-parent";
    src.end_seq = 2;
    src.continuation = {ev("turn/start", 2, 1730000010200LL)};
    SessionCreateOptions opts;
    opts.inherited_event_count = 2;
    opts.parent_source = src;
    auto missing_marker = fk.createSession(make_hdr("fork-no-marker", true), {}, opts);
    CHECK(!missing_marker.ok() && missing_marker.error().code == "SESSION_FORK_MISSING_INHERITED_MARKER");
    check_no_dir("fork-no-marker");
  }
  {
    SessionForkParentSource src;
    src.session_id = "fork-parent";
    src.end_seq = 4;
    src.continuation = {ev("session/end-seed", 4, 1730000010200LL)};
    SessionCreateOptions opts;
    opts.inherited_event_count = 4;
    opts.parent_source = src;
    auto prefix_short = fk.createSession(make_hdr("fork-short-prefix", true), {}, opts);
    CHECK(!prefix_short.ok() && prefix_short.error().code == "SESSION_FORK_PREFIX_NOT_PERSISTED");
    check_no_dir("fork-short-prefix");
  }
  {
    SessionForkParentSource src;
    src.session_id = "missing-parent";
    src.end_seq = 0;
    src.continuation = {ev("session/end-seed", 0, 1730000010200LL)};
    SessionCreateOptions opts;
    opts.inherited_event_count = 0;
    opts.parent_source = src;
    auto no_parent = fk.createSession(make_hdr("fork-orphan", true), {}, opts);
    CHECK(!no_parent.ok() && no_parent.error().code == "SESSION_NOT_FOUND");
    check_no_dir("fork-orphan");
  }
  {
    auto seed = SessionStore::buildForkSeed({ev("turn/start", 0, 1730000010100LL),
                                             ev("session/title", 1, 1730000010200LL)},
                                            2, 1730000019999LL);
    CHECK(seed.size() == 3 && seed[2].time_ms == 1730000010200LL);
    auto bad_normal = fk.createSession(make_hdr("fork-normal-bad", true), seed);
    CHECK(!bad_normal.ok() && bad_normal.error().code == "SESSION_SEED_INHERITED_COUNT_MISMATCH");
    check_no_dir("fork-normal-bad");
    SessionCreateOptions opts;
    opts.inherited_event_count = 2;
    auto ok_normal = fk.createSession(make_hdr("fork-normal-ok", true), seed, opts);
    CHECK(ok_normal.ok());
    if (ok_normal) {
      CHECK(ok_normal.value().nextSeq() == 3);
      const auto p = ok_normal.value().logPath();
      ok_normal.value().close();
      auto loaded = fk.readSession(p);
      CHECK(loaded.ok() && loaded.value().inherited_event_count == 2);
    }
  }
  {
    SessionCreateOptions opts;
    opts.inherited_event_count = 1;
    auto unseeded = fk.createSession(make_hdr("unseeded-count", false), {}, opts);
    CHECK(!unseeded.ok() && unseeded.error().code == "SESSION_SEED_INHERITED_COUNT_MISMATCH");
    check_no_dir("unseeded-count");
    SessionCreateOptions opts0;
    opts0.inherited_event_count = 0;
    auto ok_unseeded = fk.createSession(make_hdr("unseeded-zero", false), {}, opts0);
    CHECK(ok_unseeded.ok());
    if (ok_unseeded) ok_unseeded.value().close();
    auto marker_unseeded = fk.createSession(make_hdr("unseeded-marker", false),
                                            {ev("session/end-seed", 0, 1730000010100LL)});
    CHECK(!marker_unseeded.ok() && marker_unseeded.error().code == "SESSION_SEED_MARKER_INVALID");
    check_no_dir("unseeded-marker");
  }
}

}  // namespace

int main() {
  testPathEncoding();
  testDualLockProtocols();
  testSessionStoreV4AndRecovery();
  testWorkspaceStorageAndCredentials();
  testLoneSurrogateAndStreamingScan();
  testUtf8CodePointSliceAndImageMetadata();
  testBoundedFileStreamScanEdgeCases();
  testSessionForkParentSource();

  if (g_failures == 0) {
    std::cout << "[PASS] All M1 dsh_compat tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
