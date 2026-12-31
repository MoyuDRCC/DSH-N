#include "base/crypto.h"
#include "base/utf.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/world_registry.h"
#include "exec/runtime/sandbox_runner.h"
#include "net/http_transport.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                     \
  do {                                                                                  \
    if (!(expr)) {                                                                      \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n'; \
      ++g_failures;                                                                     \
    }                                                                                   \
  } while (0)

// 无 SeSecurityPrivilege 的令牌写 SACL 会失败于 win32=1314；只跳过这一真实失败形态
bool isSaclPrivilegeDenied(const dsh::Error& e) {
  return e.code == "ACL_APPLY_FAILED" && e.message.find("win32=1314") != std::string::npos;
}

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    path = std::filesystem::temp_directory_path() / ("dsh_exec_t_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void testWorkspaceBoundaryAndEditDiff() {
  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::WorkspaceWrite);

  // 正常写入 + 读取 + 编辑 Diff
  CHECK(world->writeFile({"hello.txt", "line1\nhello world\nline3\n", true}).ok());
  auto rd = world->readFile({"hello.txt", 1, 10, 4096});
  CHECK(rd.ok() && rd.value().total_lines == 3);

  auto ed = world->editFile({"hello.txt", "hello world", "hello DSH-N", false});
  CHECK(ed.ok() && ed.value().replacements == 1);
  CHECK(ed.value().unified_diff.find("-hello world") != std::string::npos);
  CHECK(ed.value().unified_diff.find("+hello DSH-N") != std::string::npos);

  // 多处匹配且 replace_all == false 时必须拒绝（防止静默误改首处）
  CHECK(world->writeFile({"dup.txt", "same\nsame\n", true}).ok());
  auto ambig = world->editFile({"dup.txt", "same", "changed", false});
  CHECK(!ambig.ok() && ambig.error().code == "AMBIGUOUS_TARGET");
  auto all_ok = world->editFile({"dup.txt", "same", "changed", true});
  CHECK(all_ok.ok() && all_ok.value().replacements == 2);

  // git_diff 命令注入与危险参数必须被拦截
  auto bad_git1 = world->gitDiff("HEAD; echo PWNED", {});
  CHECK(!bad_git1.ok() && bad_git1.error().code == "UNSAFE_GIT_ARGS");
  auto bad_git2 = world->gitDiff("--output=evil.txt", {});
  CHECK(!bad_git2.ok() && bad_git2.error().code == "UNSAFE_GIT_FLAG");

  // 越权路径穿越必须被沙箱拒绝
  auto esc_read = world->readFile({"../../Windows/System32/drivers/etc/hosts", 1, 5, 1024});
  CHECK(!esc_read.ok() && esc_read.error().code == "PATH_OUTSIDE_WORKSPACE");

  // ReadOnly 模式必须拒绝写入
  world->setSandboxMode(dsh::agent::SandboxMode::ReadOnly);
  auto ro_write = world->writeFile({"blocked.txt", "nope", true});
  CHECK(!ro_write.ok() && ro_write.error().code == "READ_ONLY_SANDBOX");

  // Grep & Glob
  auto grep = world->searchFiles({"DSH-N", "", true, false, 20}, {});
  CHECK(grep.ok() && grep.value().size() == 1 && grep.value()[0].line == 2);
  auto glob = world->searchFiles({"*.txt", "", true, true, 20}, {});
  CHECK(glob.ok() && glob.value().size() == 2);
}

void testSandboxedShellAndWebFetchSsrf() {
  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::WorkspaceWrite);

  // 运行沙箱命令（验证正常宿主下成功执行；外层已处于 WRITE_RESTRICTED 沙箱时严格 Fail-Closed 绝不裸跑）
  dsh::agent::ProcessRequest pr;
  pr.command = "echo DSH_SANDBOX_OK";
  pr.timeout_ms = 10'000;
  auto out = world->runCommand(pr, {});
#if defined(_WIN32)
  if (dsh::exec::isCurrentProcessWriteRestricted()) {
    CHECK(!out.ok() && out.error().code == "RESTRICTED_TOKEN_FAILED");
  } else
#endif
  if (!out.ok() && isSaclPrivilegeDenied(out.error())) {
    std::cout << "[SKIP] sandboxed command assertions: current token lacks SeSecurityPrivilege (win32=1314)\n";
  } else {
    CHECK(out.ok());
    if (out) {
      CHECK(out.value().exit_code == 0);
      CHECK(out.value().stdout_text.find("DSH_SANDBOX_OK") != std::string::npos);
    }
  }

  // 验证内置工具注册（移除冗余 list_dir/git_diff，补齐完整标准工具集与双向别名解析）与 web_fetch SSRF 拦截
  dsh::agent::ToolRegistry reg;
  std::shared_ptr<dsh::net::IHttpTransport> http = dsh::net::createDefaultHttpTransport();
  dsh::exec::registerBuiltinTools(reg, world, http);
  CHECK(reg.schemas().size() == 21);  // exit_plan_mode 按 plan_entered 渐进披露
  CHECK(reg.find("list_dir") == nullptr && reg.find("git_diff") == nullptr);
  CHECK(reg.find("workflow") == nullptr && reg.find("run_workflow") == nullptr && reg.find("ralph") == nullptr);
  CHECK(reg.find("read") != nullptr && reg.find("read_file") != nullptr && reg.find("read_image") != nullptr);
  CHECK(reg.find("edit") != nullptr && reg.find("edit_file") != nullptr && reg.find("apply_patch") != nullptr);
  CHECK(reg.find("write") != nullptr && reg.find("write_file") != nullptr);
  CHECK(reg.find("bash") != nullptr && reg.find("run_shell") != nullptr && reg.find("pwsh") != nullptr);
  CHECK(reg.find("job_output") != nullptr && reg.find("job_list") != nullptr && reg.find("job_kill") != nullptr);
  CHECK(reg.find("skill") != nullptr && reg.find("ask_user_question") != nullptr && reg.find("exit_plan_mode") != nullptr);
  CHECK(reg.find("present") != nullptr);

  auto fetch = reg.find("web_fetch");
  CHECK(fetch != nullptr);
  dsh::agent::ToolExecutionContext ctx;
  auto ssrf_res = fetch->execute({{"url", "http://169.254.169.254/latest/meta-data/"}}, ctx);
  CHECK(ssrf_res.is_error);
  CHECK(ssrf_res.output.find("SSRF_BLOCKED") != std::string::npos);
}

void testWin32WorkspaceWriteIsolationAndIdempotentAcl() {
#if defined(_WIN32)
  TempDir ws_dir;
  TempDir temp_dir;
  TempDir outside_dir;
  auto world = std::make_shared<dsh::exec::LocalWorld>(ws_dir.path, dsh::agent::SandboxMode::WorkspaceWrite);

  // 1) 宿主自身已处于外层 WRITE_RESTRICTED 沙箱时严格 Fail-Closed，不再尝试 ACL
  if (dsh::exec::isCurrentProcessWriteRestricted()) {
    dsh::agent::ProcessRequest fc_req;
    fc_req.command = "Write-Output 'SHOULD_FAIL_CLOSED'";
    auto fc_res = world->runCommand(fc_req, {});
    CHECK(!fc_res.ok() && fc_res.error().code == "RESTRICTED_TOKEN_FAILED");
    return;
  }

  // 2) 直接测试 NTFS 目录三合一授权（Capability SID + Everyone DENY FILE_DELETE_CHILD + SACL Low Label）与 O(1) 幂等跳过
  const auto s0 = dsh::exec::winSandboxGrantStats();
  // 非提权令牌缺少 SeSecurityPrivilege 时写 SACL 返回 ACL_APPLY_FAILED(win32=1314)；仅此情形跳过，其它失败照常 FAIL
  auto skipPrivilegeDenied = [&](const dsh::Error& e) {
    if (!isSaclPrivilegeDenied(e)) {
      std::cout << "[INFO] ACL grant failed: " << e.code << " " << e.message << "\n";
      return false;
    }
    CHECK(dsh::exec::winSandboxGrantStats().acl_applies == s0.acl_applies);
    std::cout << "[SKIP] SACL/Low-label assertions: current token lacks SeSecurityPrivilege (win32=1314)\n";
    return true;
  };
  auto ws_grant = dsh::exec::provisionWinSandboxDirectory(ws_dir.path, false);
  if (!ws_grant.ok()) {
    if (!skipPrivilegeDenied(ws_grant.error())) CHECK(ws_grant.ok());
    return;
  }
  auto temp_grant = dsh::exec::provisionWinSandboxDirectory(temp_dir.path, true);
  if (!temp_grant.ok()) {
    if (!skipPrivilegeDenied(temp_grant.error())) CHECK(temp_grant.ok());
    return;
  }
  const auto s1 = dsh::exec::winSandboxGrantStats();
  CHECK(s1.acl_applies >= s0.acl_applies + 2);

  // 二次重复授权同一工作区与私有临时目录：必须命中 O(1) 精确跳过，零磁盘重刷
  CHECK(dsh::exec::provisionWinSandboxDirectory(ws_dir.path, false).ok());
  CHECK(dsh::exec::provisionWinSandboxDirectory(temp_dir.path, true).ok());
  const auto s2 = dsh::exec::winSandboxGrantStats();
  CHECK(s2.exact_skips >= s1.exact_skips + 2);
  CHECK(s2.acl_applies == s1.acl_applies);

  // 清理会话私有临时目录（撤销 tempWriteSid ACE 并删除目录）
  dsh::exec::cleanupWinSandboxTempDir(temp_dir.path);
  CHECK(!std::filesystem::exists(temp_dir.path));

  // 3) 子进程受限令牌隔离实测
  std::filesystem::path escaped_file = outside_dir.path / "escaped.txt";
  dsh::agent::ProcessRequest ok_req;
  ok_req.command =
      "Set-Content -Path 'inside.txt' -Value 'ok_ws' -Encoding utf8; "
      "Set-Content -Path (Join-Path $env:TEMP 'tmp_ok.txt') -Value 'ok_tmp' -Encoding utf8; "
      "cmd /d /c echo GRANDCHILD_PIPE_OK";
  ok_req.timeout_ms = 15'000;
  auto ok_res = world->runCommand(ok_req, {});
  CHECK(ok_res.ok());
  if (ok_res.ok()) {
    CHECK(ok_res.value().exit_code == 0);
    CHECK(ok_res.value().stdout_text.find("GRANDCHILD_PIPE_OK") != std::string::npos);
  }
  CHECK(std::filesystem::exists(ws_dir.path / "inside.txt"));

  std::string outside_u8 = dsh::utf::wideToUtf8(escaped_file.wstring());
  dsh::agent::ProcessRequest esc_req;
  esc_req.command = "Set-Content -LiteralPath '" + outside_u8 + "' -Value 'pwned' -ErrorAction Stop";
  esc_req.timeout_ms = 10'000;
  auto esc_res = world->runCommand(esc_req, {});
  CHECK(esc_res.ok());
  if (esc_res.ok()) {
    CHECK(esc_res.value().exit_code != 0);
  }
  CHECK(!std::filesystem::exists(escaped_file));
#endif
}

void testEnvironmentExtraRootsAndSessionWorldIsolation() {
  TempDir root;
  TempDir root2;
  TempDir extra_a;
  TempDir extra_b;
  TempDir extra_c;
  const auto u8 = [](const std::filesystem::path& p) { return dsh::utf::wideToUtf8(p.wstring()); };

  auto world = std::make_shared<dsh::exec::LocalWorld>(root.path, dsh::agent::SandboxMode::WorkspaceWrite);
  const auto file_a = u8(extra_a.path / "allowed.txt");
  CHECK(!world->resolveWorkspacePath(file_a, true).ok());
  world->setSessionEnvironmentWritableRoots({u8(extra_a.path)});
  CHECK(world->resolveWorkspacePath(file_a, true).ok());
  world->addWritableRoot(extra_c.path);
  const auto global_file = u8(extra_c.path / "global.txt");
  CHECK(world->resolveWorkspacePath(global_file, true).ok());
  const auto extras = world->sandboxExtraWritableDirs();
  CHECK(std::find(extras.begin(), extras.end(), u8(extra_a.path)) != extras.end());
  CHECK(std::find(extras.begin(), extras.end(), u8(extra_c.path)) != extras.end());
  world->setSessionEnvironmentWritableRoots({});
  auto revoked = world->resolveWorldPath(file_a, true);
  CHECK(!revoked.ok() && revoked.error().code == "PATH_OUTSIDE_WORKSPACE");
  // 会话 setter 只替换会话字段，不覆盖 addWritableRoot 的全局根。
  CHECK(world->resolveWorkspacePath(global_file, true).ok());

  // RO 只保存候选但不授权；一次性 escalate 到 WW 的克隆同时保留环境根与全局根，原 RO 世界不受污染。
  world->setSessionEnvironmentWritableRoots({u8(extra_a.path)});
  world->setSandboxMode(dsh::agent::SandboxMode::ReadOnly);
  auto ro_env = world->resolveWorldPath(file_a, true);
  CHECK(!ro_env.ok() && ro_env.error().code == "READ_ONLY_SANDBOX");
  const auto ro_extras = world->sandboxExtraWritableDirs();
  CHECK(std::find(ro_extras.begin(), ro_extras.end(), u8(extra_a.path)) == ro_extras.end());
  CHECK(std::find(ro_extras.begin(), ro_extras.end(), u8(extra_c.path)) != ro_extras.end());
  auto escalated = dsh::exec::LocalWorld::resolveEscalated(world, "workspace-write");
  CHECK(escalated && escalated->sandboxMode() == dsh::agent::SandboxMode::WorkspaceWrite);
  CHECK(escalated->resolveWorkspacePath(file_a, true).ok());
  CHECK(escalated->resolveWorkspacePath(global_file, true).ok());
  auto escalated_local = std::dynamic_pointer_cast<dsh::exec::LocalWorld>(escalated);
  CHECK(escalated_local != nullptr);
  if (escalated_local) {
    const auto esc_extras = escalated_local->sandboxExtraWritableDirs();
    CHECK(std::find(esc_extras.begin(), esc_extras.end(), u8(extra_a.path)) != esc_extras.end());
    CHECK(std::find(esc_extras.begin(), esc_extras.end(), u8(extra_c.path)) != esc_extras.end());
  }
  CHECK(world->sandboxMode() == dsh::agent::SandboxMode::ReadOnly);

  // 两个同目录会话必须是各自独立的 LocalWorld；A 的环境根不会授予 B，clone 保留会话自己的 extras。
  dsh::exec::WorldRegistry worlds(dsh::agent::SandboxMode::WorkspaceWrite);
  auto a = worlds.resolveForMode("env-session-a", u8(root.path), dsh::agent::SandboxMode::WorkspaceWrite);
  auto b = worlds.resolveForMode("env-session-b", u8(root.path), dsh::agent::SandboxMode::WorkspaceWrite);
  CHECK(a && b && a != b);
  auto local_a = std::dynamic_pointer_cast<dsh::exec::LocalWorld>(a);
  auto local_b = std::dynamic_pointer_cast<dsh::exec::LocalWorld>(b);
  CHECK(local_a && local_b);
  if (local_a && local_b) {
    local_a->setSessionEnvironmentWritableRoots({u8(extra_a.path)});
    CHECK(local_a->resolveWorkspacePath(file_a, true).ok());
    auto b_denied = local_b->resolveWorldPath(file_a, true);
    CHECK(!b_denied.ok() && b_denied.error().code == "PATH_OUTSIDE_WORKSPACE");
    auto cloned = local_a->cloneWithSandboxMode(dsh::agent::SandboxMode::WorkspaceWrite);
    CHECK(cloned->resolveWorkspacePath(file_a, true).ok());
    local_b->setSessionEnvironmentWritableRoots({u8(extra_b.path)});
    CHECK(!local_b->resolveWorldPath(file_a, true).ok());
    // 同一会话换 root 必须重建正确 root 的世界，不能命中旧 session 缓存。
    local_a->setSandboxMode(dsh::agent::SandboxMode::ReadOnly);
    CHECK(local_b->sandboxMode() == dsh::agent::SandboxMode::WorkspaceWrite);
    auto b2 = worlds.resolveForMode("env-session-b", u8(root2.path), dsh::agent::SandboxMode::WorkspaceWrite);
    CHECK(b2 && b2 != b);
    std::error_code eq_ec;
    CHECK(std::filesystem::equivalent(std::filesystem::path(dsh::utf::utf8ToWide(b2->workspaceRoot())), root2.path, eq_ec) && !eq_ec);
    CHECK(!b2->resolveWorkspacePath(file_a, true).ok());
    CHECK(b2->resolveWorkspacePath(u8(root2.path / "inside.txt"), true).ok());
  }
}

}  // namespace

int main() {
  testWorkspaceBoundaryAndEditDiff();
  testSandboxedShellAndWebFetchSsrf();
  testWin32WorkspaceWriteIsolationAndIdempotentAcl();
  testEnvironmentExtraRootsAndSessionWorldIsolation();

  if (g_failures == 0) {
    std::cout << "[PASS] All M3 dsh_exec & sandbox tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
