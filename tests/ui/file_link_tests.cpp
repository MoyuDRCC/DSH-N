#include "base/thread_pool.h"
#include "base/utf.h"
#include "el/markdown/document.h"
#include "el/widgets/code_editor.h"
#include "exec/world/local_world.h"
#include "ui/state/dock_file_ops.h"
#include "ui/state/dock_workbench_state.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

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
  explicit ScopedTempDir(const std::wstring& prefix) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = std::filesystem::temp_directory_path() / (prefix + L"-" + std::to_wstring(stamp));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

void writeTextFile(const std::filesystem::path& p, const std::string& content) {
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void testElcppMarkdownSafeUrlsAndInlineCodeLinks() {
  using namespace el::markdown;

  // 1. isSafeUrl 放行本地文件、file://、反斜杠路径与 :line 行号后缀，拦截危险协议
  CHECK(isSafeUrl(L"file:///E:/work/test.md#L10"));
  CHECK(isSafeUrl(L"main.cpp:42"));
  CHECK(isSafeUrl(L"main.cpp:42:5"));
  CHECK(isSafeUrl(L"main.cpp:42-50"));
  CHECK(isSafeUrl(L"src\\ui\\app.cpp:18"));
  CHECK(isSafeUrl(L"src/ui/app.cpp#L10-L20"));
  CHECK(isSafeUrl(L"C:\\workspace\\a.cpp"));
  CHECK(isSafeUrl(L"https://example.com/a"));
  CHECK(!isSafeUrl(L"javascript:alert(1)"));
  CHECK(!isSafeUrl(L"vbscript:msgbox(1)"));
  CHECK(!isSafeUrl(L"data:text/html,<script>"));

  // 2. compileMarkdown 保留上述文件链接及 <file://...> 自动链接
  ParseOptions opt;
  opt.sanitize = true;
  const std::wstring md =
      L"[a](file:///E:/work/doc.md#L10) "
      L"[b](main.cpp:42) "
      L"[c](src\\app.cpp:12) "
      L"<file:///E:/work/auto.md> "
      L"[bad](javascript:alert(1))";
  const CompiledDocument doc = compileMarkdown(md, opt);
  CHECK(doc.blocks.size() == 1);
  if (!doc.blocks.empty()) {
    std::vector<std::wstring> urls;
    for (const auto& inl : doc.blocks[0]->inlines) {
      if (inl.kind == MdInline::Kind::Link && !inl.url.empty()) {
        urls.push_back(inl.url);
      }
    }
    CHECK(urls.size() == 4);
    if (urls.size() == 4) {
      CHECK(urls[0] == L"file:///E:/work/doc.md#L10");
      CHECK(urls[1] == L"main.cpp:42");
      CHECK(urls[2] == L"src\\app.cpp:12");
      CHECK(urls[3] == L"file:///E:/work/auto.md");
    }
  }

  // 3. layoutInlines 结合 InlineCodeLinkResolver 将命中的行内代码变为可点击链接
  const CompiledDocument code_doc = compileMarkdown(L"`src/main.cpp:8` and `plain_ident`", opt);
  CHECK(code_doc.blocks.size() == 1);
  if (!code_doc.blocks.empty()) {
    InlineLayoutOptions lopt;
    lopt.baseFont.size = 14.f;
    lopt.monoFont.size = 12.f;
    lopt.maxWidth = 600.f;
    lopt.codeLinkResolver = [](std::wstring_view code) -> std::wstring {
      if (code == L"src/main.cpp:8") return L"src/main.cpp#L8";
      return {};
    };
    const InlineFlowLayout flow = layoutInlines(code_doc.blocks[0]->inlines, lopt);
    CHECK(flow.valid());
    const InlineHitResult hit_first = hitTestInlineFlow(flow, el::Point{8.f, 8.f}, nullptr);
    CHECK(hit_first.hit);
    CHECK(hit_first.isLink);
    CHECK(hit_first.url == L"src/main.cpp#L8");

    const InlineHitResult hit_last = hitTestInlineFlow(flow, el::Point{flow.width - 8.f, 8.f}, nullptr);
    CHECK(hit_last.hit);
    CHECK(!hit_last.isLink);
  }
}

void testParseMarkdownFileLink() {
  using dsh::ui::parseMarkdownFileLink;

  {
    auto r = parseMarkdownFileLink(L"src/ui/app_controller.cpp#L728-L736");
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"src/ui/app_controller.cpp");
      CHECK(r->line == 728);
    }
  }
  {
    auto r = parseMarkdownFileLink(L"src\\ui\\app_controller.cpp:42:7");
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"src\\ui\\app_controller.cpp");
      CHECK(r->line == 42);
    }
  }
  {
    auto r = parseMarkdownFileLink(L"main.cpp:15-30");
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"main.cpp");
      CHECK(r->line == 15);
    }
  }
  {
    auto r = parseMarkdownFileLink(L"C:\\workspace\\repo\\demo.cpp:99");
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"C:\\workspace\\repo\\demo.cpp");
      CHECK(r->line == 99);
    }
  }
  {
    auto r = parseMarkdownFileLink(L"file:///C:/workspace/my%20file/%E6%B5%8B%E8%AF%95.md#L12");
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"C:/workspace/my file/测试.md");
      CHECK(r->line == 12);
    }
  }
  {
    auto r = parseMarkdownFileLink(L"file:///home/dev/app.cpp:7", true);
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"/home/dev/app.cpp");
      CHECK(r->line == 7);
    }
  }

  CHECK(!parseMarkdownFileLink(L"https://example.com/a.md").has_value());
  CHECK(!parseMarkdownFileLink(L"http://localhost:8080/x").has_value());
  CHECK(!parseMarkdownFileLink(L"mailto:test@example.com").has_value());
  CHECK(!parseMarkdownFileLink(L"tel:123456").has_value());
  CHECK(!parseMarkdownFileLink(L"tel:100-200").has_value());
  CHECK(!parseMarkdownFileLink(L"#section-1").has_value());
  CHECK(!parseMarkdownFileLink(L"notes.md?raw=1").has_value());
  CHECK(!parseMarkdownFileLink(L"bad%ZZescape.md").has_value());

  // 非法行号或倒序范围：仍识别为文件链接，仅忽略行号（line=0）
  {
    auto r = parseMarkdownFileLink(L"main.cpp:0");
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"main.cpp");
      CHECK(r->line == 0);
    }
  }
  {
    auto r = parseMarkdownFileLink(L"main.cpp:50-10");
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"main.cpp");
      CHECK(r->line == 0);
    }
  }

  // 含 # / % / ? 的路径经 encodeFileLinkUrl 编码后回传 parseMarkdownFileLink 应无损还原
  {
    const std::wstring encoded = dsh::ui::encodeFileLinkUrl(L"E:\\work\\c#\\100%done?.cpp", 28);
    auto r = parseMarkdownFileLink(encoded);
    CHECK(r.has_value());
    if (r) {
      CHECK(r->path == L"E:\\work\\c#\\100%done?.cpp");
      CHECK(r->line == 28);
    }
  }
}

void testDockWorkspaceIndexAndExternalReadOnlyPreview() {
  ScopedTempDir root(L"dsh-filelink-test");
  const std::filesystem::path ws_dir = root.dir / L"workspace";
  const std::filesystem::path ext_file = root.dir / L"outside.cpp";
  writeTextFile(ws_dir / L"src" / L"app.cpp", "line1\nline2\nline3\n");
  writeTextFile(ws_dir / L"docs" / L"guide.md", "# Hello\n");
  writeTextFile(ws_dir / L"a" / L"dup.txt", "a");
  writeTextFile(ws_dir / L"b" / L"dup.txt", "b");
  writeTextFile(ext_file, "ext-v1\nline2\n");

  auto world = std::make_shared<dsh::exec::LocalWorld>(ws_dir, dsh::agent::SandboxMode::WorkspaceWrite);
  dsh::ThreadPool pool(1);
  dsh::ui::DockWorkbenchState dock;
  dock.initDefaultTabs();

  // 1. 异步扫描后验证 O(1) 工作区文件提及索引（精确匹配、唯一文件名匹配、重名歧义拒绝）
  std::atomic<bool> scan_done{false};
  dock.refreshWorkspaceFilesAsync(
      pool, world, {},
      [&](el::Slot fn, el::PostScope) {
        fn();
        scan_done.store(true, std::memory_order_release);
      });
  for (int i = 0; i < 100 && !scan_done.load(std::memory_order_acquire); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(scan_done.load(std::memory_order_acquire));
  CHECK(dock.workspaceFilesVersion() > 0);
  CHECK(dock.resolveWorkspaceFileMention(L"src/app.cpp") == L"src/app.cpp");
  CHECK(dock.resolveWorkspaceFileMention(L"./src\\app.cpp") == L"src/app.cpp");
  CHECK(dock.resolveWorkspaceFileMention(L"guide.md") == L"docs/guide.md");
  CHECK(dock.resolveWorkspaceFileMention(L"dup.txt").empty());
  CHECK(dock.resolveWorkspaceFileMention(L"app").empty());

  // 2. 打开工作区内文件（可写，且附带行号时切换源码视图并调用 controller->flashLine）
  bool ws_open_ok = false;
  dock.openWorkspaceFileAsync(
      pool, world, L"src/app.cpp", 2, {}, nullptr,
      [&](dsh::Result<void> r) { ws_open_ok = r.ok(); });
  CHECK(ws_open_ok);
  const std::wstring ws_app_key = std::filesystem::weakly_canonical(ws_dir / L"src" / L"app.cpp").wstring();
  const auto* ws_tab = dock.findOpenFile(ws_app_key);
  CHECK(ws_tab != nullptr);
  if (ws_tab) {
    CHECK(!ws_tab->read_only);
    CHECK(!ws_tab->preview_mode);
    CHECK(ws_tab->controller != nullptr);
  }

  // 3. 在 WorkspaceWrite 沙箱下打开工作区外绝对路径 -> 只读预览成功、刷新生效、编辑/保存被安全拦截
  bool ext_open_ok = false;
  dock.openWorkspaceFileAsync(
      pool, world, ext_file.wstring(), 2, {}, nullptr,
      [&](dsh::Result<void> r) { ext_open_ok = r.ok(); });
  CHECK(ext_open_ok);
  const std::wstring ext_key = std::filesystem::weakly_canonical(ext_file).wstring();
  const auto* ext_tab = dock.findOpenFile(ext_key);
  CHECK(ext_tab != nullptr);
  if (ext_tab) {
    CHECK(ext_tab->read_only);
    CHECK(ext_tab->content == L"ext-v1\nline2\n");
  }
  CHECK(!dock.updateOpenFileContent(ext_key, L"mutated"));
  bool ext_save_rejected = false;
  dock.saveOpenFileAsync(
      pool, world, ext_key, nullptr,
      [&](dsh::Result<void> r) { ext_save_rejected = (!r.ok() && r.error().code == "READ_ONLY_FILE"); });
  CHECK(ext_save_rejected);

  writeTextFile(ext_file, "ext-v2\n");
  bool ext_reload_ok = false;
  dock.reloadOpenFileAsync(
      pool, world, ext_key, nullptr,
      [&](dsh::Result<void> r) { ext_reload_ok = r.ok(); });
  CHECK(ext_reload_ok);
  ext_tab = dock.findOpenFile(ext_key);
  CHECK(ext_tab != nullptr && ext_tab->content == L"ext-v2\n");

  // 4. 打开工作区内目录 -> 定位并激活右侧 files 页签，且目标目录已展开
  bool dir_open_ok = false;
  dock.openWorkspaceFileAsync(
      pool, world, L"src", 0, {}, nullptr,
      [&](dsh::Result<void> r) { dir_open_ok = r.ok(); });
  CHECK(dir_open_ok);
  const auto files_tab_id = dock.dockModel()->findContentTab(L"files", L"workspace-files");
  CHECK(files_tab_id.valid());
  bool saw_src_child = false;
  for (const auto& row : dock.visibleFileTreeRows()) {
    if (row.rel_path == L"src/app.cpp") saw_src_child = true;
  }
  CHECK(saw_src_child);
}

}  // namespace

int main() {
  testElcppMarkdownSafeUrlsAndInlineCodeLinks();
  testParseMarkdownFileLink();
  testDockWorkspaceIndexAndExternalReadOnlyPreview();
  if (g_failures > 0) {
    std::cerr << "Total failures: " << g_failures << '\n';
    return 1;
  }
  std::cout << "dsh_file_link_tests passed.\n";
  return 0;
}
