#include "plugin/desktop/cua/cua_ptc_bridge.h"

namespace dsh::plugin::cua {

// 生成注入给 QuickJS PTC 沙盒的类型声明；根据配置按需暴露或隐藏 use_system_input / scroll 能力
std::string buildCuaPtcFacadeDts(bool allow_system_input) {
  std::string out = R"DTS(
interface CuaWindowBounds {
  left: number;
  top: number;
  width: number;
  height: number;
}

interface CuaAppSummary {
  selector: string;
  app_id: string;
  name: string;
  exe_path: string;
  aumid: string;
  running: boolean;
  window_count: number;
}

interface CuaStateResult {
  snapshot_id: string;
  window: { window_id: string; title: string; exe_name: string; pid: number; bounds: CuaWindowBounds; dpi: number; minimized: boolean; foreground: boolean; elevated: boolean };
  element_count: number;
  truncated: boolean;
  hasUnreadableElements: boolean;
  diff_applied: boolean;
  diff_fallback_reason?: string;
  tree: string;
}

interface CuaPointOpts {
  element_id?: string;
  snapshot_id?: string;
  x?: number;
  y?: number;
  relative?: boolean;
)DTS";
  if (allow_system_input) {
    out += "  use_system_input?: boolean;\n";
  }
  out += R"DTS(}

interface CuaWindowHandle {
  readonly window_id: string;
  readonly title: string;
  readonly exe_name: string;
  readonly pid: number;
  readonly bounds: CuaWindowBounds;
  readonly dpi: number;
  readonly minimized: boolean;
  readonly foreground: boolean;
  readonly elevated: boolean;
  activate(): Promise<JsonValue>;
  show(): Promise<JsonValue>;
  getState(opts?: { details?: boolean; show_diff?: boolean; max_elements?: number; max_depth?: number }): Promise<CuaStateResult>;
  screenshot(): Promise<Image>;
  listActions(snapshot_id: string, element_id: string): Promise<JsonValue>;
  performAction(snapshot_id: string, element_id: string, uia_action: string, argument?: JsonValue): Promise<JsonValue>;
  invoke(snapshot_id: string, element_id: string): Promise<JsonValue>;
  setValue(snapshot_id: string, element_id: string, value: string): Promise<JsonValue>;
  selectText(snapshot_id: string, element_id: string, text: string, opts?: { selection_type?: "text" | "cursor_before" | "cursor_after"; prefix?: string; suffix?: string }): Promise<JsonValue>;
  mouseMove(opts: CuaPointOpts): Promise<JsonValue>;
  click(opts: CuaPointOpts & { button?: "left" | "right" | "middle"; clicks?: number; hold_ms?: number; modifiers?: string[] }): Promise<JsonValue>;
  toggleMouse(direction: "down" | "up", opts?: { button?: "left" | "right" | "middle")DTS";
  if (allow_system_input) out += "; use_system_input?: boolean";
  out += R"DTS( }): Promise<JsonValue>;
  drag(opts: { from_x: number; from_y: number; to_x: number; to_y: number; relative?: boolean; button?: "left" | "right" | "middle"; modifiers?: string[]; duration_ms?: number; steps?: number)DTS";
  if (allow_system_input) out += "; use_system_input?: boolean";
  out += R"DTS( }): Promise<JsonValue>;
)DTS";
  if (allow_system_input) {
    out += "  scroll(opts: CuaPointOpts & { delta_x?: number; delta_y?: number }): Promise<JsonValue>;\n";
  }
  out += R"DTS(  typeText(text: string, opts?: {)DTS";
  if (allow_system_input) out += " use_system_input?: boolean ";
  out += R"DTS(}): Promise<JsonValue>;
  paste(text: string, opts?: { format?: "text" | "html")DTS";
  if (allow_system_input) out += "; use_system_input?: boolean";
  out += R"DTS( }): Promise<JsonValue>;
  pressKey(key: string, opts?: { modifiers?: string[])DTS";
  if (allow_system_input) out += "; use_system_input?: boolean";
  out += R"DTS( }): Promise<JsonValue>;
  sendKeyEvent(key: string, direction: "down" | "up", opts?: {)DTS";
  if (allow_system_input) out += " use_system_input?: boolean ";
  out += R"DTS(}): Promise<JsonValue>;
}

interface CuaAppHandle {
  readonly app_handle: string;
  readonly app_id: string;
  readonly name: string;
  readonly exe_path: string;
  readonly aumid: string;
  readonly running: boolean;
  readonly windows: CuaWindowHandle[];
  launch(): Promise<CuaWindowHandle[]>;
  listWindows(): Promise<CuaWindowHandle[]>;
}

/** High-level Windows Computer Use facade (UIA first, Level 4 background window messages by default). Call `inspect(img)` to view a `screenshot()` Image. */
declare const cua: {
  getCapabilities(): Promise<JsonValue>;
  listApps(): Promise<{ count: number; apps: CuaAppSummary[] }>;
  findApps(query?: string, max_matches?: number): Promise<{ count: number; apps: CuaAppSummary[] }>;
  getApp(selector: string): Promise<CuaAppHandle>;
  getActionSchema(uia_action?: string): Promise<JsonValue>;
  releaseHeldInputs(): Promise<{ released: number }>;
};
)DTS";
  return out;
}

// 生成运行时冻结的 globalThis.cua 代理对象，封装 camelCase/snake_case 参数归一化与句柄绑定
std::string buildCuaPtcFacadeJs() {
  return R"JS(
(() => {
  if (globalThis.cua) return;

  const callCua = (payload) => globalThis.tools.computer_use(payload);

  // 兼容脚本中常见的驼峰写法，统一映射为底层 computer_use 工具的 snake_case 字段
  const normalizeOpts = (opts) => {
    if (!opts || typeof opts !== 'object') return {};
    const out = {};
    for (const [k, v] of Object.entries(opts)) {
      if (v === undefined) continue;
      if (k === 'useSystemInput') out.use_system_input = v;
      else if (k === 'showDiff') out.show_diff = v;
      else if (k === 'maxElements') out.max_elements = v;
      else if (k === 'maxDepth') out.max_depth = v;
      else if (k === 'holdMs') out.hold_ms = v;
      else if (k === 'durationMs') out.duration_ms = v;
      else if (k === 'selectionType') out.selection_type = v;
      else if (k === 'elementId') out.element_id = v;
      else if (k === 'snapshotId') out.snapshot_id = v;
      else if (k === 'windowId') out.window_id = v;
      else if (k === 'fromX') out.from_x = v;
      else if (k === 'fromY') out.from_y = v;
      else if (k === 'toX') out.to_x = v;
      else if (k === 'toY') out.to_y = v;
      else if (k === 'deltaX' || k === 'deltaLinesX') out.delta_x = v;
      else if (k === 'deltaY' || k === 'deltaLinesY') out.delta_y = v;
      else out[k] = v;
    }
    return out;
  };

  // 构造不可变窗口句柄：预绑定 app_handle / window_id，并将所有操作转发至统一工具入口
  function makeWindowHandle(appHandle, raw) {
    const winId = String(raw?.window_id ?? '');
    const base = (action, extra) => callCua({ ...normalizeOpts(extra), action, app_handle: appHandle, window_id: winId });
    return Object.freeze({
      window_id: winId,
      title: String(raw?.title ?? ''),
      exe_name: String(raw?.exe_name ?? ''),
      pid: Number(raw?.pid ?? 0),
      bounds: raw?.bounds ?? { left: 0, top: 0, width: 0, height: 0 },
      dpi: Number(raw?.dpi ?? 96),
      minimized: Boolean(raw?.minimized),
      foreground: Boolean(raw?.foreground),
      elevated: Boolean(raw?.elevated),
      activate: () => base('activate'),
      show: () => base('show'),
      getState: (opts) => base('get_state', opts),
      screenshot: () => base('screenshot'),
      listActions: (snapshot_id, element_id) => callCua({ action: 'list_actions', snapshot_id, element_id }),
      performAction: (snapshot_id, element_id, uia_action, argument) => {
        const p = { action: 'perform_action', snapshot_id, element_id, uia_action };
        if (argument !== undefined) p.argument = argument;
        return callCua(p);
      },
      invoke: (snapshot_id, element_id) => callCua({ action: 'invoke', snapshot_id, element_id }),
      setValue: (snapshot_id, element_id, value) => callCua({ action: 'set_value', snapshot_id, element_id, value: String(value ?? '') }),
      selectText: (snapshot_id, element_id, text, opts) =>
        callCua({ ...normalizeOpts(opts), action: 'select_text', snapshot_id, element_id, text: String(text ?? '') }),
      mouseMove: (opts) => base('mouse_move', opts),
      click: (opts) => base('click', opts),
      toggleMouse: (direction, opts) => base('toggle_mouse', { ...normalizeOpts(opts), direction }),
      drag: (opts) => base('drag', opts),
      scroll: (opts) => base('scroll', opts),
      typeText: (text, opts) => base('type_text', { ...normalizeOpts(opts), text: String(text ?? '') }),
      paste: (text, opts) => base('paste', { ...normalizeOpts(opts), text: String(text ?? '') }),
      pressKey: (key, opts) => base('press_key', { ...normalizeOpts(opts), key: String(key ?? '') }),
      sendKeyEvent: (key, direction, opts) => base('send_key_event', { ...normalizeOpts(opts), key: String(key ?? ''), direction }),
    });
  }

  // 构造不可变应用句柄：冻结元数据并将窗口数组封装为带方法的 CuaWindowHandle
  function makeAppHandle(raw) {
    const appHandle = String(raw?.app_handle ?? '');
    const wrapWins = (arr) => (Array.isArray(arr) ? arr.map((w) => makeWindowHandle(appHandle, w)) : []);
    return Object.freeze({
      app_handle: appHandle,
      app_id: String(raw?.app_id ?? ''),
      name: String(raw?.name ?? ''),
      exe_path: String(raw?.exe_path ?? ''),
      aumid: String(raw?.aumid ?? ''),
      running: Boolean(raw?.running),
      windows: wrapWins(raw?.windows),
      launch: async () => {
        const r = await callCua({ action: 'launch_app', app_handle: appHandle });
        return wrapWins(r?.windows);
      },
      listWindows: async () => {
        const r = await callCua({ action: 'list_windows', app_handle: appHandle });
        return wrapWins(r?.windows);
      },
    });
  }

  globalThis.cua = Object.freeze({
    getCapabilities: () => callCua({ action: 'get_capabilities' }),
    listApps: () => callCua({ action: 'list_apps' }),
    findApps: (query, max_matches) => {
      const p = { action: 'find_apps' };
      if (query !== undefined && query !== null) p.query = String(query);
      if (typeof max_matches === 'number') p.max_matches = max_matches;
      return callCua(p);
    },
    getApp: async (selector) => makeAppHandle(await callCua({ action: 'get_app', selector: String(selector ?? '') })),
    getActionSchema: (uia_action) => {
      const p = { action: 'get_action_schema' };
      if (uia_action !== undefined && uia_action !== null) p.uia_action = String(uia_action);
      return callCua(p);
    },
    releaseHeldInputs: () => callCua({ action: 'release_held_inputs' }),
  });
})();
)JS";
}

}  // namespace dsh::plugin::cua
