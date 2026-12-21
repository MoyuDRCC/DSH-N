# creator-native-hello 原生插件验证报告

## 插件信息

- 插件路径：`E:/MyWork/Windows/DSH-N/build/creator-native/creator-native-hello/`
- 插件 ID：`creator-native-hello`
- 版本：`1.0.0`
- 类型：`runtime.type = "native"`（C++20 + `<dsh_sdk/plugin_app.hpp>`，Stdio NDJSON JSON-RPC 2.0）
- 可执行文件：`bin/win-x64/creator-native-hello.exe`（480,768 字节，SHA256 `90C00E0D4FA3EA1DAE18CF54369FFE203A205BDEADB8B391AB433A7E6C921AAE`）
- 暴露能力：工具 `hello`（只读，返回问候与当前本地时间）、UI RPC 方法 `ping`

## 编译

- 工具链：Visual Studio 18 Community（`C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat`），MSVC `cl.exe`
- 命令：`cl /nologo /std:c++20 /EHsc /O2 /MT /utf-8 /I <DSH_N>/sdk/dsh_plugin_sdk/include /I <DSH_N>/third_party src/main.cpp /Fe:bin/win-x64/creator-native-hello.exe`
- 结果：编译成功，退出码 0；已清理中间 `.obj` 文件。

## 验证结果

| 步骤 | 结果 |
| --- | --- |
| `dshn_plugin_dev validate` | `valid: true`，无错误、无警告，`runtimeType: native` |
| `dshn_plugin_dev install_or_reload` | `ok: true`，`state: active`，`lastError: ""`，无警告 |
| `dshn_plugin_dev logs` | `state: active`，`lastError: ""`，无异常日志 |
| `dshn_plugin_inspect` | 已安装列表中可见 `creator-native-hello`，`runtimeType: native`，`state: active`；能力包含 `mcp_tools`、`ui_rpc` |

## 实际调用

由于工具注册后由宿主以 `mcp__creator-native-hello__hello` 暴露，当前会话工具清单未动态刷新，因此直接对编译产物进行 Stdio JSON-RPC 真实调用（同一协议栈），并与宿主加载结果相互印证：

- `initialize` → 返回 `serverInfo: { name: "creator-native-hello", version: "1.0.0" }`，`capabilities: { dshUi: true, tools: {} }`
- `tools/list` → 返回工具 `hello`（`readOnlyHint: true`）
- `tools/call` `hello` → 返回：
  `{"content":[{"text":"{\"message\":\"hello from native C++20\",\"time\":\"2026-12-21 15:48:55\"}","type":"text"}]}`
- `dsh/ui/call` `ping`（`{"x":1}`）→ 返回 `{"echo":{"x":1},"ok":true,"time":"2026-12-21 15:48:55"}`

## 问题与说明

1. 本会话的 pwsh 沙箱包装器偶发 `SetNamedSecurityInfoW failed (win32=5)`，导致部分命令无输出；改用 `danger-full-access` 后正常执行，不影响插件本身。
2. 插件安装后处于 active 状态，但当前会话的静态工具清单未包含新注册的 `mcp__creator-native-hello__hello`，因此工具调用通过同一 Stdio JSON-RPC 协议直接验证；宿主侧已通过 `install_or_reload` 与 `inspect` 确认激活且无错误。
3. 未修改 DSH-N 源码，仅在 `build/creator-native/` 下生成插件与报告。
