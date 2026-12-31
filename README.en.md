<div align="center">

<img src="res/icons/dsh-native-256.png" alt="DSH-N Logo" width="96" height="96" />

# DSH-N (DeepSeek Harness Native)

**A high-performance native C++20 desktop application & headless CLI for DeepSeek Harness**

Zero Electron · Zero Node.js Runtime · `160 ms` Cold Start · `57 MB` Private RAM · `11.7 MB` Installer · Shared `$DSH_HOME` Ecosystem with DSH `0.4.1-alpha.1`

[中文](README.md) | **English**

[![License](https://img.shields.io/badge/License-Apache%202.0-blue.svg?style=flat-square)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus&logoColor=white)](CMakeLists.txt)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64%20%7C%20Linux%20x64-2ea44f?style=flat-square)](CMakePresets.json)
[![DSH Compat](https://img.shields.io/badge/DSH%20Compat-0.4.1--alpha.1-4D6BFE?style=flat-square)](src/compat)
[![GPU UI](https://img.shields.io/badge/UI%20Engine-elcpp%20(D2D%20%7C%20Vulkan%20%7C%20Cairo)-6E56CF?style=flat-square)](https://github.com/MoyuDRCC/elcpp)
[![CTest](https://img.shields.io/badge/CTest-22%20Suites-brightgreen?style=flat-square)](tests/CMakeLists.txt)

[Features](#features) · [Benchmarks](#benchmarks) · [Screenshots](#screenshots) · [Plugin System vs DSH](#plugin-differences) · [Connectors & MCP](#connectors) · [Architecture](#architecture) · [Quick Start](#quickstart)

<br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/screenshots/chat-dark.png" />
  <source media="(prefers-color-scheme: light)" srcset="docs/screenshots/chat-light.png" />
  <img src="docs/screenshots/chat-dark.png" alt="DSH-N Native Desktop Workbench" width="100%" />
</picture>

</div>

---

<a id="features"></a>
## ✨ Why DSH-N?

**DSH-N** is an independent, community-built native C++20 implementation of [DeepSeek Harness (DSH)](https://github.com/deepseek-ai/deepseek-harness), shipping both a GPU-accelerated desktop application and a zero-UI headless CLI. It aligns with official DSH `0.4.1-alpha.1` capabilities, UI interactions, 7 official Connectors, and the MCP ecosystem while eliminating the Electron, Chromium, and Node.js memory and disk overhead.

### Key Highlights

- **⚡ Ultra-Lightweight & Zero Idle CPU**: The complete Windows x64 release folder (desktop + CLI + icons) is **`46.74 MB`** and the NSIS installer is **`11.73 MB`** (a **95.8%** reduction vs. the `1,120.1 MB` Electron install directory). Cold startup to first frame takes **`160.6 ms`**, steady private memory is **`57.2 MB`**, and idle CPU usage over 1.5 s is **`0.00 ms` (0.0%)**.
- **🔄 Seamless Bidirectional `$DSH_HOME` Interop**: Directly shares Zstd incremental session logs (`session.v4.jsonl.zstd`, including `environment/change` environment following), layered `cordis.patch.yml`, and `.credentials.yaml` (with 30 s cross-process file locking) under `~/.dsh`, along with `storages/workspace.json` v3 and `storages/schedule.json` v3 for multi-folder workspace environments and schedule targets, allowing instant switching between DSH-N and official DSH.
- **🎨 Native GPU Declarative UI ([elcpp](https://github.com/MoyuDRCC/elcpp))**: Direct2D / DirectComposition on Windows and Vulkan / Cairo on Linux. Compact **`416-byte`** UI nodes, `Scope` localized hover recomposition, multi-dirty-rect partial repaint, and 120 Hz spring animations stay smooth across 800+ sessions. Ships built-in zero-hash `zh-CN` / `en` strings plus external locale JSON support for 6 additional languages (`ja/de/es/fr/pt/ru`). UI text covered by the bundled catalog is localized; DSH-N-only strings with no upstream source fall back to English.
- **🧩 Isolated Native Plugin Architecture (`.dshn`)**: Replaces Node.js / Cordis with a topological C++20 `PluginManager` supporting **QuickJS sandboxed scripts** (`script`) and **native C++ binaries** (`native`, `sdk/dsh_plugin_sdk`) over Stdio NDJSON JSON-RPC 2.0 (a manifest without `runtime` is a declarative UI-only bundle), paired with declarative native UI slots and a built-in `PluginUiGateway` (WebView2 DirectComposition + multiplexed SSE).
- **🔌 7 Official Connectors & Full MCP Ecosystem**: Native support for Feishu, WeCom, DingTalk, Tencent Meeting, Notion, Tencent Docs, and Linear (21 SHA-256 checksums, mirror race probing, 5-phase account management), plus custom MCP servers (`stdio` / `Streamable HTTP` / `SSE`), OAuth 2.1 (RFC 9728 / 8414 / 9207 / 7591), `on-demand` tool loading, and one-click 4-source import from **Codex / Claude Code / Kimi Code / ZCode** (with HMAC-SHA256 anti-TOCTOU verification).
- **🖥️ Native Computer Use & Human-in-the-Loop Built-in Browser**:
- **Computer Use (CUA)**: Runs on the local Windows desktop only — defaults to non-intrusive **Level 4 background window messages**, with on-demand secondary approval for explicit **Level 1 system input** (`scroll` uses the system pointer without a separate approval); includes WGC hardware capture (`~61 ms` P50), UIA incremental diff, lossless clipboard preservation, cobalt glow borders & physical virtual pointer, multi-window floating live cast, double-Esc emergency stop / pause. CUA is gated by both the global switch and the active Agent preset: Agent mode (PTC) exposes `cua`, Legacy mode exposes `cua_run_code`, Chat and Minimal do not enable CUA by default, and custom presets can opt in explicitly via `cuaExposedTool`.
  - **Built-in Browser (`browser-use`)**: Zero-Node native **Edge WebView2 + CDP** right-dock browser (offscreen keep-alive, semantic snapshots, responsive & device viewport emulation) sharing CUA's motion & color kernel (cobalt/amber glow border, physical virtual pointer, click ripples, element spotlight & radar scan with zero screenshot pollution), per-session **Pause / Manual Takeover / Emergency Stop** loop, collapsed-dock floating mini status pill, and compact chat action rows with screenshot click-reticle overlays.
- **🧠 Complete Agent Engineering Workbench**: Multi-protocol LLM routing (DeepSeek Messages, OpenAI Completions & Responses, Anthropic Messages, Google Gemini), 3-lane Trajectory Inspector, Win32 ConPTY persistent shell, QuickJS PTC orchestration runtime, multi-level Subagents & Agent Team DAGs, scheduled jobs, Git Worktree, SSH remote workspaces, Voice Input, and Read Aloud.
- **🗂️ Workspace Environment Model & Schedule Storage v3**: Aligns with the 0.4.1-alpha.1 v3 workspace store — each workspace owns one environment that may list several local folders; Sessions follow their environment through `environment/change` in the log, and additional folders become session-isolated writable roots only under `workspace-write`. An Edit workspace dialog manages the name and folders, the session panel shows the owning workspace row, and the schedule store moves to v3: new-session targets belong to a workspace by `workspaceId`, resolve from the call source, and can be picked in the UI. Windows installs reject adding the application installation directory or a descendant as a workspace (error code `workspace/installation-directory`, message includes the full path) and ask for explicit confirmation in the UI; existing workspaces are unaffected.
- **🔎 Streaming Session Search & Permanent Deletion**: Sidebar session search runs on the `sessionSearch` streaming provider (NFKC + full case folding, CJK bigram candidates, UTF-16 highlight ranges, incremental indexing), and `session_search` / `session_event_search` take upstream-aligned `fields`; Sessions support permanent deletion with write-ownership reservation, atomic rename to `~deleting-`, deletion-set stop orchestration, and a confirmation dialog.
- **🧠 Model & Context Governance for 0.4.1-alpha.1**: `auxiliary-model` routes (session title, Timeline report, independent translation share or pick a model), the `pi-ai` 1.12 catalog (44 providers / 1767 models; text-only models replace historical images with a text placeholder and reject new images before sending), the `agent/request-finish` hook, and pressure compaction (defaults 0.9 / 32768 without reserving the request output cap); session forks atomically publish the parent's stored prefix and inherit completed subagent steps, and are offered only for normally finished turns with a final assistant reply (interrupted/crashed turns stay disabled).
- **🧭 Session Modes for 0.4.1-alpha.1**: Agent mode is the default for new tasks; Chat auto-enables on first use or when opening an imported conversation (and stays off after an explicit disable); Legacy mode lives behind Advanced settings, Minimal stays hidden, and the built-in Creator mode is removed — `cordis` acts as a Legacy alias when not declared by a custom preset and keeps its original log ID. Old default values (`standard`/`cordis`/`minimal`) migrate to Agent mode, and the compaction prompt no longer appends the two trailing checkpoint instructions.
- **🛡️ Auto Review (auto permission, experimental)**: With the Automatic Review plugin enabled, Auto mode reviews all tool calls of one assistant reply as a batch (`run_code` counts as one call). Read-only tools and `write`/`edit`/`str_replace_editor` inside the writable workspace are skipped by default (`safeCalls` can turn the shortcut off). Any denial stops the whole batch (`AUTO_REVIEW_DENIED` for denied calls, `AUTO_REVIEW_STOPPED` for the rest), and a reviewer failure asks the user once when a human is available. A missing or disabled plugin denies the batch with `AUTO_PRESET_UNAVAILABLE`; disabling the plugin at runtime tightens active Auto sessions to workspace-write instead of ever running unreviewed with full access. DeepSeek reviewer ids use a stricter policy, other models use the standard policy, and the reviewer model follows the current conversation by default.

---

<a id="benchmarks"></a>
## 📊 Measured Performance & Footprint

> Environment: Windows 11 x64 (MSVC Release `/O2`), measured on a local release build, a real `~/.dsh/sessions` corpus of 813 sessions, `dsh_desktop --budget`, and `dsh_perf_bench`.

### 1. Distribution Size (Apples-to-Apples)

| Artifact | DSH-N (Native C++20) | Official DSH (Electron / Node.js) | Comparison |
| --- | --- | --- | --- |
| Complete Windows x64 release folder | **`46.74 MB`** (6 files: desktop + CLI + icons) | `1,120.1 MB` (measured install dir) | **-95.8% (~24.0× smaller)** |
| Windows graphical installer (NSIS) | **`11.73 MB`** (NSIS graphical installer) | — | Single lightweight installer |
| Desktop binary (`dsh_desktop.exe`) | **`34.36 MB`** | Bundles Chromium + Node.js runtime | Self-contained native binary |
| Headless CLI (`dsh_cli.exe`) | **`12.36 MB`** | Requires Node.js + `node_modules` | Zero GUI dependencies |

### 2. Runtime Resource Budget & 813-Session Real Corpus

| Metric | Measured Result | Mechanism |
| --- | --- | --- |
| Cold startup to first frame (`--budget`) | **`160.61 ms`** | Pure native binary, zero JS bundle parse |
| Steady startup memory (`--budget`) | **`57.2 MB`** Private / **`75.2 MB`** Working Set | `elcpp` **`416-byte`** retained UI nodes |
| Pure idle 1500 ms window CPU time | **`0.00 ms`** (0.0% background load) | Event-driven frame scheduling |
| 813-session steady 5 s disk read rate | **`0.000 MB/s`** (`ReadOps = 0`) | Directory `mtime` cache + `session_index.json` |
| 813-session steady frame render time | Avg **`0.81 ms`** (max `1.96 ms`) | Zero main-thread disk I/O + async projection |
| 2 s continuous sidebar hover sweep | Avg **`2.26 ms`** (P95 `5.85 ms`, `0 MB` disk read) | `el::ui::Scope` per-row localized hover isolation |

### 3. Core Engine Microbenchmarks (`dsh_perf_bench`)

| Benchmark (12,508 events / 250 turns) | Result | Notes |
| --- | --- | --- |
| Full session projection (`SessionViewProjector`) | **`88.88 ms`** | **`140,730 events/sec`** (9,504 trajectory rows) |
| Zstd cold session streaming load (96 KB `.jsonl.zst`) | **`109.51 ms`** | Single-pass streaming decompress + project |
| Visible chat row filter (5,250 → 3,000 rows) | **`14.79 µs`** | **`0.000 µs`** on cached frames (**341.9×** faster than O(M²)) |
| `TurnNavigator` binary jump lookup (100,000 ops) | **`16.18 ns/op`** | O(log T) across compacted history |
| 37-node plugin topological boot benchmark | **`4.07 ms`** | Hot enable+disable cycle: **`25.41 µs/cycle`** |
| 10-way rolling read-only tool pool (100 calls) | **`1.64 ms`** | Amortized **`16.39 µs/call`** |
| Win32 ConPTY persistent shell warm command | **`10.66 ms/cmd`** | **10×+** faster than cold `pwsh.exe` (~120–250 ms) |
| Footprint after 23,500-event + plugin/PTY stress | **`55.82 MB`** Private | Working Set `68.26 MB`, Peak `88.23 MB` |

---

<a id="screenshots"></a>
## 🖼️ Screenshots

> Captured at 1600×1000 from Windows x64 Release in an isolated synthetic demo `$DSH_HOME` with zero personal data.

### Dark & Light Desktop Workbench

<table>
  <tr>
    <td width="50%" align="center">
      <img src="docs/screenshots/chat-dark.png" alt="Dark Theme Workbench" />
      <br /><sub><b>Dark Workbench</b> (syntax-highlighted code, Markdown tables, diffs & deliverables)</sub>
    </td>
    <td width="50%" align="center">
      <img src="docs/screenshots/chat-light.png" alt="Light Theme Workbench" />
      <br /><sub><b>Light Workbench</b> (native custom chrome & clean light typography)</sub>
    </td>
  </tr>
</table>

### 3-Lane Trajectory Inspector

Visualizes turns, steps, token usage, and millisecond latencies across **Input / Model / Tool** swimlanes with instant search:

<img src="docs/screenshots/trajectory-dark.png" alt="3-Lane Trajectory Inspector" width="100%" />

### Official Connectors, Custom MCP & Plugins Center

<table>
  <tr>
    <td width="50%" align="center">
      <img src="docs/screenshots/connectors-light.png" alt="Connectors and Custom MCP Tab" />
      <br /><sub><b>Connectors Tab</b> (7 official brand SVGs, Import/Add & Custom MCP list)</sub>
    </td>
    <td width="50%" align="center">
      <img src="docs/screenshots/connector-detail-dark.png" alt="Notion Official Connector Detail" />
      <br /><sub><b>Connector Detail</b> (2× preview artwork, 5-phase Account section & MCP status)</sub>
    </td>
  </tr>
</table>

<details>
<summary><b>Expand: Plugins Center Overview (Built-in & Experimental Plugins)</b></summary>
<br />
<img src="docs/screenshots/plugins-overview-light.png" alt="Plugins Center Overview" width="100%" />
</details>

---

<a id="plugin-differences"></a>
## 🧩 Plugin System & Architectural Differences vs. Official DSH

Because DSH-N eliminates Node.js and Chromium completely, its plugin system is natively redesigned while staying compatible at the data, MCP, and skill layers:

| Dimension | Official DeepSeek Harness (DSH) | DSH-N (Native C++20) |
| --- | --- | --- |
| **Host Framework** | Node.js + **Cordis** DI runtime + `pnpm` | Native C++20 **Topological `PluginManager`**, zero Node/npm/pnpm |
| **Package Format** | npm packages (`@deepseek-ai/dsh-*`) under profile `node_modules` | Built-in C++ plugins (CLI built-ins + desktop CUA / Voice / Read Aloud) + external **`.dshn` archives** (`$DSH_HOME/plugins/<id>/plugin.json`) |
| **External Runtimes** | In-process Node.js ESM / CJS modules | **2 isolated runtimes**: ① **`script`** (embedded **QuickJS** sandbox, an in-process actor calling Host API directly); ② **`native`** (`bin/<win-x64\|linux-x64>/` + header-only C++ SDK `sdk/dsh_plugin_sdk`), communicating over **Stdio NDJSON full-duplex JSON-RPC 2.0**. A manifest without `runtime` is a declarative UI-only bundle; `command` is an MCP server declaration, not a `.dshn` plugin runtime |
| **UI Extensions** | Bundled **React** components sharing host DOM / Store | **Dual-track Native + Sandboxed Web UI**: ① declarative native slots (sidebar pages, context menus, composer/message buttons, QuickPick / FormModal / Confirm dialogs); ② built-in **`PluginUiGateway`** (`127.0.0.1:0`, WebView2 DirectComposition, multiplexed SSE, auto-injected `/__dsh/theme.css` & `window.dsh`) |
| **Isolation & Fault Tolerance** | Shares host Node/Electron process memory | Capability allowlist (`agent_hooks`, `host_ui`, `host_workspaces`, `host_sessions`), hook timeout circuit breaker, per-component toggles, automatic request cancellation on crash |
| **Creation Mode** | Cordis dynamic hot-reloader (`dsh-cordis-host-runner`) | Built-in `plugin-dev-tools`: Agent can scaffold, pack, hot-install `.dshn` QuickJS / Native plugins and inspect runtime logs |
| **Ecosystem Compatibility** | Runs third-party npm Cordis plugins & experimental IM packages | ✅ **100% Interoperable**: All MCP servers (`stdio`/HTTP/SSE/OAuth 2.1), `SKILL.md` skill packages, 7 official Connectors, and official built-in features<br />⚠️ **Not directly runnable**: Third-party npm Cordis plugins requiring Node.js/React host APIs must be ported to `.dshn` (QuickJS/Native) or exposed via MCP; unshipped experimental IM bot bundles are excluded |

<details>
<summary><b>Expand: `.dshn` Archive Layout & Minimal C++ Native Plugin Example</b></summary>

```text
my-plugin.dshn (ZIP archive)
├── plugin.json                 # Manifest: id, runtime(script|native), capabilities, UI slots & config_schema
├── main.js                     # script mode: QuickJS sandbox entry (zero external deps)
├── bin/
│   ├── win-x64/my_plugin.exe   # native mode: Windows x64 binary
│   └── linux-x64/my_plugin     # native mode: Linux x64 binary
└── web/
    └── index.html              # Optional web view (auto-injects /__dsh/theme.css & window.dsh.invoke)
```

Using the header-only SDK [plugin_app.hpp](sdk/dsh_plugin_sdk/include/dsh_sdk/plugin_app.hpp):

```cpp
#include <dsh_sdk/plugin_app.hpp>

int main() {
  dsh::sdk::PluginApp app("my-plugin", "1.0.0");
  app.addTool({"ping", "Health check", {{"type", "object"}}, /*read_only=*/true},
              [](const nlohmann::json&) { return R"({"ok":true})"; });
  app.addUiMethod("status", [](const nlohmann::json&) { return nlohmann::json{{"ready", true}}; });
  return app.run();
}
```

</details>

### React Slot Surface (upstream slots)

`.dshn` script plugins can also register real React components with `dsh.slots.register(options, 'component.js')`: the built-in `SlotBroker` hosts the upstream `surface.plugin.page` (Plugins → Slots) and `settings.section` (Settings → Plugin settings) list slots, rendered by a shared WebView2 Surface with React 19.3.1 (sharing `react` / `react-dom` / `react/jsx-runtime` and `@tanstack/react-virtual`). Component props match upstream: `props` / `slot` / `entry` / `intent` / `t` / `locale` / `storeName` / `useStore`; Store seats, intents and `dsh.slots.onAction` share the same controlled message channel. Examples: [examples/react-surface-demo](examples/react-surface-demo), [examples/settings-surface-demo](examples/settings-surface-demo).

### Host Version Compatibility & Exact-Version Exemptions

Before installing, updating, rolling back or enabling an external plugin, DSH-N checks the DSH host version declared by the plugin using upstream semantics: `engines.dsh` takes priority and decides alone (ignoring `peerDependencies`); otherwise every `@deepseek-ai/dsh` / `@deepseek-ai/dsh-*` peer range must be satisfied; `workspace:^` / `workspace:~` / `workspace:*` resolve to the current host version. Prerelease versions participate in comparisons (for example `0.4.1-alpha.1` satisfies `^0.4.0-rc.0` but not `>=0.4.0`); empty, malformed or invalid ranges are rejected.

When an incompatible exact version must run, grant an exact-version exemption in `$DSH_HOME/profiles/desktop/compatibility.json` (same file and semantics as official DSH):

```json
{
  "my-plugin@1.2.3": ["0.4.1-alpha.1"],
  "@scope/some-plugin@2.0.0": ["0.2.5", "0.4.1-alpha.1"]
}
```

- Keys are `<owner>@<exact SemVer>` and values must be arrays of exact DSH versions (no ranges, wildcards or `v` prefixes). A grant applies only to that exact plugin version and exact host version; plugin or DSH upgrades never inherit it.
- `<owner>` accepts both DSH-N plugin ids (e.g. `my-plugin`) and upstream-style npm package names (including `@scope/name`). Both key families coexist in one file, and upstream entries no longer make the file look corrupt to DSH-N. DSH-N plugins match by their manifest `id@version` (an unscoped npm name equal to the id is the same key); scoped upstream entries are preserved and can be managed with the CLI below, but DSH-N plugin ids are unscoped — use the plugin's `id@version` key to exempt a DSH-N plugin.
- If the file is unreadable, not JSON, not an object, or any record has a non-exact key or version list, the offending record is ignored with a warning; while warnings exist the whole file is not rewritable until repaired, and the remaining valid records still apply.

```bash
dsh_cli --plugins version-exemptions
dsh_cli --plugins allow-version my-plugin@1.2.3 --dsh-version 0.4.1-alpha.1 --accept-risk
dsh_cli --plugins allow-version @scope/some-plugin@2.0.0 --dsh-version 0.4.1-alpha.1 --accept-risk
dsh_cli --plugins revoke-version @scope/some-plugin@2.0.0 --dsh-version 0.2.5
```

Granting requires an explicit `--accept-risk` and may only approve the exact version of the running host; revocation may remove a current or historical host version selected with `--dsh-version`. Writes are atomic under a cross-process file lock. Granting or revoking does not reload live plugins (retry activation, restart the app, or reinstall for the change to take effect).

---

<a id="connectors"></a>
## 🔌 Official Connectors & MCP Ecosystem

### 7 Official Connectors

| Connector | Type | Highlights |
| --- | --- | --- |
| **Feishu (`feishu`)** | CLI Connector | Official CLI download (SHA-256 verified), embedded `SKILL.md`, 5-phase account lifecycle |
| **WeCom (`wecom`)** | CLI Connector | Docs / Calendar / Meetings / Todos / Messages, mirror-raced binary & upstream skills download |
| **DingTalk (`dingtalk`)** | CLI Connector | Calendar / Todos / Docs / AI Tables / Chats, configurable `releaseUrls` mirrors & timeouts |
| **Tencent Meeting (`tencent-meeting`)** | CLI Connector | Meetings / Recordings / Minutes / Reports, non-blocking async CLI runner |
| **Notion (`notion`)** | Managed OAuth MCP | Streamable HTTP, RFC 9728 path-priority discovery, one-click browser OAuth |
| **Tencent Docs (`tencent-docs`)** | Managed OAuth MCP | Path-scoped protected resource discovery, 5-phase account projection, `on-demand` tools |
| **Linear (`linear`)** | Managed OAuth MCP | Issues / Projects / Comments, 30 s cross-process locked passive token refresh |

### Custom MCP & Security

- **All Transports**: `stdio` (Windows overlapped named pipes with 0% idle CPU; POSIX async-signal-safe pre-built `argv`/`envp`/`PATH` + `FD_CLOEXEC` + `setpgid` process group cleanup), `Streamable HTTP`, and `Legacy SSE` (strict same-origin endpoint validation).
- **OAuth 2.1 + PKCE S256**: RFC 9728 §3.1 path-priority discovery, RFC 8414, RFC 9207 `iss` verification, RFC 7591 dynamic client registration (isolated per loopback `redirect_uri` and deferred until commit), atomic `can_commit` guard inside the 30 s file lock, and grant-only sign-out.
- **Layered Patch & One-Click Import**: Dual-layer `cordis.patch.yml` (`$DSH_HOME` inherited layer + `profiles/desktop` override layer) with optimistic `revision` conflict protection and byte-exact preservation of `!!js` / unknown blocks; imports existing MCP configs from **Codex**, **Claude Code**, **Kimi Code**, and **ZCode** with cross-source deduplication, HMAC-SHA256 anti-TOCTOU verification, and `stdio` risk confirmation.

---

<a id="architecture"></a>
## 🏗️ Architecture

DSH-N enforces a strict acyclic static-library DAG (694 C/C++ source files), keeping business logic cleanly separated from the desktop UI:

```mermaid
flowchart TD
  base["dsh_base<br/>Logging / UTF-8 / SHA-256 / Secure Wipe / ThreadPool"]
  net["dsh_net<br/>HTTP/1.1 / SSE / URL & SSRF Guard"]
  compat["dsh_compat<br/>Zstd Sessions / cordis.patch.yml / .credentials.yaml"]
  account["dsh_account<br/>DeepSeek Account / PKCE / Loopback Callback Server"]
  llm["dsh_llm<br/>Multi-Protocol Gateway (DeepSeek / OpenAI / Anthropic / Gemini)"]
  agent["dsh_agent<br/>AgentLoop / Compaction / Subagents / Team DAG / Dynamic Skills"]
  exec["dsh_exec<br/>ConPTY / Worktree / SSH / QuickJS PTC / Built-in Tools"]
  proto["dsh_proto<br/>MCP (stdio/SSE/HTTP/OAuth 2.1) / LSP / SDK & ACP RPC"]
  plugin["dsh_plugin<br/>Topological Plugin Runtime / QuickJS & Native Host / Connectors / CUA"]
  uimodel["dsh_ui_model<br/>Zero-UI Session Projector / Trajectory Lanes / Tool Card Models"]
  cli["dsh_cli<br/>Headless CLI (headless / sdk / acp / plugin)"]
  ui["dsh_ui + elcpp<br/>Declarative GPU UI (D2D / Vulkan / Cairo) + PluginUiGateway"]
  desktop["dsh_desktop<br/>Native Desktop App (Custom Chrome / Tray / Crash Guard)"]

  base --> net & compat
  net & compat --> account & llm
  compat & llm --> agent
  agent & net --> exec & proto
  account --> proto
  agent & exec & proto --> plugin
  agent & compat --> uimodel
  plugin & uimodel --> cli & ui
  ui --> desktop
```

---

<a id="quickstart"></a>
## 🚀 Quick Start & Building

### Platform Support & Prerequisites

- **Supported Platforms**: **Windows x64** (Direct2D / DirectComposition) and **Linux x64** (Vulkan / Cairo)
- **Unsupported**: macOS (explicitly rejected by [CMakeLists.txt](CMakeLists.txt))
- **Toolchain**: C++20 compiler (MSVC VS 2022/2026 on Windows; GCC 11+ / Clang 16+ on Linux), CMake ≥ 3.25, Ninja
- **UI Dependency**: [elcpp](https://github.com/MoyuDRCC/elcpp) — automatically reuses sibling `../elcpp` when present, or automatically downloads `MoyuDRCC/elcpp` via CMake `FetchContent` when absent (also configurable via `DSH_ELCPP_DIR` or `DSH_ELCPP_MODE=SDK`).

### Build, Test & Package on Windows x64

Run inside a Visual Studio Developer PowerShell / `vcvars64.bat` shell:

```powershell
# 1) Clone and build Release (auto-fetches MoyuDRCC/elcpp if ../elcpp is not present)
git clone https://github.com/MoyuDRCC/DSH-N.git
cd DSH-N
cmake --preset win-x64-release
cmake --build --preset win-x64-release

# 2) Run all 22 modular CTest regression suites (cordis.patch.yml & MCP OAuth 2.1, etc.; CUA desktop tests are built but excluded from CTest)
ctest --preset win-x64-release

# 3) Run core & UI hot-path benchmarks
.\build\win-x64\release\tests\dsh_perf_bench.exe

# 4) Launch desktop app or print cold-start / memory / idle-CPU budget telemetry
.\build\win-x64\release\src\app_desktop\dsh_desktop.exe
.\build\win-x64\release\src\app_desktop\dsh_desktop.exe --budget

# 5) Window screenshot (Windows): software rendering exports the current window to PNG; the window is shown briefly
#    Prefer an isolated --dsh-home so captures never depend on or modify your real profile
.\build\win-x64\release\src\app_desktop\dsh_desktop.exe --dsh-home .\tmp-home --screenshot .\shot.png --screenshot-delay-ms 3500 --window-size 1600x1000 --open-settings presets

# 6) Package portable ZIP & NSIS graphical installer into dist/
.\tools\package_release.ps1
```

### Build on Linux x64 (Native or Windows Cross-Compile)

```bash
# Native Linux build (auto-fetches MoyuDRCC/elcpp if ../elcpp is absent)
git clone https://github.com/MoyuDRCC/DSH-N.git
cd DSH-N
cmake --preset linux-x64-release
cmake --build --preset linux-x64-release

# Cross-compile Linux x64 from Windows via zig c++ (requires sibling ../elcpp & EL_CROSS_ROOT)
cmake --preset cross-linux-x64-release
cmake --build --preset cross-linux-x64-release
```

### Headless CLI Usage

```bash
dsh_cli --version
dsh_cli --list-models
dsh_cli --profile headless --permission-mode workspace-write "Analyze build bottlenecks in this repository"
dsh_cli --profile sdk
dsh_cli --profile acp
dsh_cli --plugins list
dsh_cli --plugins install feishu
dsh_cli --plugins pack ./my-plugin -o my-plugin.dshn
dsh_cli --test-mcp
```

---

## 📂 `$DSH_HOME` Interoperability with Official DSH

DSH-N reads and writes `$DSH_HOME` (`~/.dsh` by default, or isolated via `--dsh-home <path>`):

| Path | Sharing | Purpose |
| --- | --- | --- |
| `sessions/` | **Fully Shared** | `session.v4.jsonl.zstd` event logs & directory index (including `environment/change` following) |
| `storages/workspace.json` & `storages/schedule.json` | **Fully Shared (v3)** | Workspace environments (multiple folders) & schedule targets; workspace migrates v2→v3 on startup, schedule reads v1/v2 and writes v3 |
| `cordis.patch.yml` & `profiles/desktop/cordis.patch.yml` | **Fully Shared** | Model routes, general settings, official connectors & custom MCP layered config |
| `.credentials.yaml` | **Fully Shared** | API keys, DeepSeek account & MCP OAuth grants / client records (POSIX `0600`) |
| `profiles/desktop/compatibility.json` | **Shared, upstream-compatible** | Exact-version exemptions (DSH-N `id@version` and upstream npm `package@version` keys coexist) |
| `plugins/<id>/` | DSH-N Specific | Unpacked `.dshn` external plugins (QuickJS / native binaries / web assets) |
| `dsh-native/config.json` | DSH-N Specific | Native window layout, custom shortcuts, LSP & desktop preferences |

---

## 📄 License & Acknowledgements

- Licensed under the [Apache License 2.0](LICENSE).
- Independent community native C++20 implementation — not an official DeepSeek release. Data formats, config schemas, and official connectors align with [DeepSeek Harness (DSH)](https://github.com/deepseek-ai/deepseek-harness) `0.4.1-alpha.1`.
- Powered by the native C++20 declarative GPU UI framework [elcpp](https://github.com/MoyuDRCC/elcpp).
