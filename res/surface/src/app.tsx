import * as React from 'react';
import * as ReactDOM from 'react-dom';
import * as ReactDOMClient from 'react-dom/client';
import * as JsxRuntime from 'react/jsx-runtime';
import * as JsxDevRuntime from 'react/jsx-dev-runtime';

declare const __DSH_VENDOR_ESM__: Record<string, string>;

// Surface 内共享模块表：后续 React 插件按这些标识符直接使用已随产品发布的实例。
// TanStack Virtual 两个包在启动后由预编译 ESM 载入并补进同一张表（与插件 import 得到同一模块命名空间）。
const modules: Record<string, any> = {
  react: React,
  'react-dom': ReactDOM,
  'react-dom/client': ReactDOMClient,
  'react/jsx-runtime': JsxRuntime,
  'react/jsx-dev-runtime': JsxDevRuntime,
};
const vendorModuleUrls: Record<string, string> = {};

const PROTOCOL = 1;
const wv = typeof window !== 'undefined' ? (window as any).chrome?.webview : undefined;
const transport = wv ? 'webview2' : 'preview';

type Tone = 'neutral' | 'accent' | 'success' | 'warning' | 'danger';
type Descriptor = {
  type: string;
  text?: string;
  label?: string;
  title?: string;
  subtitle?: string;
  body?: string;
  badge?: string;
  tone?: Tone;
  intent?: string;
  payload?: any;
  style?: 'primary' | 'ghost';
  disabled?: boolean;
  strong?: boolean;
  mono?: boolean;
  size?: 'sm' | 'md' | 'lg';
  value?: string;
  hint?: string;
  gap?: 'sm' | 'md';
  children?: Descriptor[];
  actions?: { label: string; intent: string; payload?: any; style?: 'primary' | 'ghost' }[];
  name?: string;         // factory 名
  props?: any;           // factory 调用方 props
  store?: string;        // Store seat 名
  storeAction?: string;  // button 调用 Store action
};

type Entry = {
  registration: number;
  id?: string;
  key?: string;
  pluginId?: string;
  title?: string;
  priority?: number;
  order?: number;
  component?: Descriptor;
  select?: any;
  locale?: string;
  store?: string;
};
type Slot = {
  key: string;
  kind: 'single' | 'list' | 'keyed' | 'chain' | 'hoc';
  owner?: string;
  declarationEpoch?: number;
  shadowed?: number;
  entries: Entry[];
  props?: any;
  content?: Descriptor | null;
  fallback?: Descriptor | null;
  entryKey?: string;
};
type FactoryDef = { name: string; pluginId?: string; component: Descriptor; locale?: string; store?: string };
type StoreDef = { name: string; state: any; actions: string[] };
type Snapshot = { protocol?: number; revision?: number; epoch?: number; locale?: string; slots: Slot[]; factories?: FactoryDef[]; stores?: StoreDef[] };
type SurfaceState = { snapshot: Snapshot; theme: 'dark' | 'light'; moduleBase?: string; view?: string; updatedAt: number };

const emptySnapshot: Snapshot = { protocol: PROTOCOL, revision: 0, epoch: 0, slots: [] };
const initialState: SurfaceState = { snapshot: emptySnapshot, theme: 'dark', moduleBase: '', view: '', updatedAt: 0 };

// 内置词表（zh/en）。
const MESSAGES: Record<string, any> = {
  zh: {
    slots: { title: '界面插槽', description: '提供浏览器插件组合界面所用的插槽注册表。' },
    slotInspector: { title: '插槽', description: '检查实时 Slot 与 Factory 树、声明属性及其在页面中的 DOM 实例。' },
  },
  en: {
    slots: { title: 'ui-slots', description: 'Slot registry for composing the browser plugin interface.' },
    slotInspector: { title: 'Slots', description: 'Inspect the live Slot and Factory tree, declaration properties, and their DOM occurrences in the page.' },
  },
};

const SurfaceContext = React.createContext<any>({ stores: {}, factories: {}, locale: 'zh', t: MESSAGES.zh });

// Store seat hooks：state 来自快照投影，actions 通过受控消息回传原生执行。
function useStore(name: string) {
  const runtime = React.useContext(SurfaceContext);
  const def = runtime.stores[name];
  const actions: Record<string, (payload?: any) => void> = {};
  for (const action of def?.actions || []) actions[action] = (payload?: any) => runtime.dispatchStoreAction(name, action, payload);
  return { state: def?.state, actions };
}
function useTranslate() { return React.useContext(SurfaceContext).t; }

// 最小外部 store：原生 push 和测试页 applySnapshot 都走同一条更新路径。
let state: SurfaceState = initialState;
const listeners = new Set<() => void>();
function setState(patch: Partial<SurfaceState>) {
  state = { ...state, ...patch, updatedAt: state.updatedAt + 1 };
  document.documentElement.dataset.theme = state.theme;
  for (const fn of listeners) fn();
}
function subscribe(fn: () => void) {
  listeners.add(fn);
  return () => listeners.delete(fn);
}
function getState() { return state; }

function postToHost(message: any) {
  if (wv) wv.postMessage(message);
  else window.parent?.postMessage(message, '*');
}

// 只接受严格更新 revision 的快照；乱序/迟到的旧快照不得覆盖已渲染状态。
function acceptSnapshot(incoming: Snapshot, theme?: 'dark' | 'light', moduleBase?: string, view?: string) {
  const nextRevision = Number(incoming?.revision ?? 0);
  const currentRevision = Number(state.snapshot?.revision ?? 0);
  const patch: Partial<SurfaceState> = {};
  if (theme) patch.theme = theme;
  if (moduleBase !== undefined && moduleBase !== state.moduleBase) patch.moduleBase = moduleBase;
  // 视图过滤与 revision 无关：同一快照可以切换到独立槽位视图（如 settings.section）。
  if (view !== undefined && view !== (state.view || '')) patch.view = view;
  if (nextRevision <= currentRevision) {
    if (Object.keys(patch).length) setState(patch);
    return false;
  }
  setState({ snapshot: incoming, ...patch });
  return true;
}

function handleHostMessage(raw: any) {
  if (!raw || typeof raw !== 'object') return;
  const message = raw as any;
  if (message.type === 'dsh.surface.snapshot' && message.snapshot) {
    acceptSnapshot(message.snapshot, message.theme === 'light' ? 'light' : 'dark',
      typeof message.moduleBase === 'string' ? message.moduleBase : undefined,
      typeof message.view === 'string' ? message.view : '');
  } else if (message.type === 'dsh.surface.theme') {
    setState({ theme: message.theme === 'light' ? 'light' : 'dark' });
  } else if (message.type === 'dsh.surface.ready-request') {
    postToHost({ type: 'dsh.surface.ready', protocol: PROTOCOL });
  } else if (message.type === 'dsh.surface.storeAction' && !wv) {
    // 无宿主预览：仅演示计数 Store 的 actions 语义；原生宿主由 intent handler 更新。
    const stores = (state.snapshot.stores || []).map((store) => {
      if (store.name !== message.store) return store;
      const next = { ...(store.state || {}) };
      if (message.action === 'increment') next.count = Number(next.count || 0) + 1;
      if (message.action === 'decrement') next.count = Number(next.count || 0) - 1;
      return { ...store, state: next };
    });
    setState({ snapshot: { ...state.snapshot, revision: Number(state.snapshot.revision || 0) + 1, stores } });
  }
}

function dispatchStoreAction(store: string, action: string, payload?: any) {
  postToHost({ type: 'dsh.surface.storeAction', protocol: PROTOCOL, store, action, payload: payload ?? null });
}

function emitIntent(slotKey: string, entry: Entry, intent: string, payload?: any) {
  postToHost({
    type: 'dsh.surface.intent',
    protocol: PROTOCOL,
    slot: slotKey,
    pluginId: entry.pluginId || '',
    registration: entry.registration,
    intent,
    payload: payload ?? null,
  });
}

// owner props 的 on* 键在宿主快照中以 true 占位；Surface 还原成回调函数，经 `$owner:` 前缀 intent 回传。
function hydrateOwnerProps(owner: any, slotKey: string, entry: Entry): Record<string, any> {
  const out: Record<string, any> = {};
  if (!owner || typeof owner !== 'object') return out;
  for (const key of Object.keys(owner)) {
    const value = owner[key];
    if (/^on[A-Z]/.test(key) && value === true) {
      out[key] = (...args: any[]) => {
        const payload = args.length === 0 ? null : (args.length === 1 ? args[0] : args);
        emitIntent(slotKey, entry, '$owner:' + key, payload);
      };
    } else {
      out[key] = value;
    }
  }
  return out;
}

function toneClass(tone?: string) { return tone ? ' tone-' + tone : ''; }

function readPath(source: any, path: string): any {
  let value = source;
  for (const part of path.split('.')) {
    if (value === null || value === undefined) return undefined;
    value = value[part];
  }
  return value;
}

// chain 的声明式选择器：纯函数 select(owner)，首个命中者当选。
function evalSelect(select: any, props: any): { hit: boolean; matched: any } {
  if (select === true) return { hit: true, matched: true };
  if (!select || typeof select !== 'object') return { hit: false, matched: null };
  if (Array.isArray(select)) return { hit: false, matched: null };
  const value = typeof select.prop === 'string' ? readPath(props, select.prop) : undefined;
  let hit = false;
  if ('all' in select) hit = Array.isArray(select.all) && select.all.every((s: any) => evalSelect(s, props).hit);
  else if ('any' in select) hit = Array.isArray(select.any) && select.any.some((s: any) => evalSelect(s, props).hit);
  else if ('not' in select) hit = !evalSelect(select.not, props).hit;
  else if ('equals' in select) hit = JSON.stringify(value) === JSON.stringify(select.equals);
  else if ('in' in select) hit = Array.isArray(select.in) && select.in.some((v: any) => JSON.stringify(v) === JSON.stringify(value));
  else if ('exists' in select) hit = (value !== undefined) === !!select.exists;
  else if ('truthy' in select) hit = !!value === !!select.truthy;
  return hit ? { hit: true, matched: value === undefined ? true : value } : { hit: false, matched: null };
}

// 描述符文本里的 ${path} 绑定：来自 owner props / matched / hoc children 的投影。
function interpolate(text: string | undefined, ctx: any): string {
  if (!text) return '';
  return text.replace(/\$\{([^}]+)\}/g, (_m, path) => {
    const value = readPath(ctx, path.trim());
    if (value === undefined || value === null) return '';
    return typeof value === 'string' ? value : JSON.stringify(value);
  });
}

// 外部插件 ESM 模块通过 import map 复用 Surface 已加载的 React 实例：
// 共享模块对象 -> 小型 ESM shim（blob URL）；不复制 React，也不允许插件访问主 UI DOM。
let importMapInstalled = false;
function installSharedModuleImportMap() {
  if (importMapInstalled || typeof document === 'undefined') return;
  const shared = (window as any).__DSH_SURFACE_MODULES__;
  if (!shared || !shared.react) return;
  const shim = (key: string) => {
    const source = shared[key];
    if (!source) return '';
    const names = Object.keys(source).filter((k) => k !== 'default' && /^[A-Za-z_$][\w$]*$/.test(k));
    const lines = ['const m = window.__DSH_SURFACE_MODULES__[' + JSON.stringify(key) + '];', 'export default m;'];
    for (const name of names) lines.push('export const ' + name + ' = m[' + JSON.stringify(name) + '];');
    return URL.createObjectURL(new Blob([lines.join('\n')], { type: 'text/javascript' }));
  };
  const imports: Record<string, string> = {};
  for (const [specifier, key] of [
    ['react', 'react'],
    ['react-dom', 'react-dom'],
    ['react-dom/client', 'react-dom/client'],
    ['react/jsx-runtime', 'react/jsx-runtime'],
    ['react/jsx-dev-runtime', 'react/jsx-dev-runtime'],
  ] as [string, string][]) {
    const url = shim(key);
    if (url) imports[specifier] = url;
  }
  // 预编译的 TanStack ESM 直接作为 import map 目标；其内部 react / react-dom / virtual-core 仍按裸标识符解析。
  for (const specifier of ['@tanstack/virtual-core', '@tanstack/react-virtual']) {
    if (vendorModuleUrls[specifier]) imports[specifier] = vendorModuleUrls[specifier];
  }
  const map = document.createElement('script');
  map.type = 'importmap';
  map.textContent = JSON.stringify({ imports });
  document.head.appendChild(map);
  importMapInstalled = true;
}

const reactModuleCache = new Map<string, Promise<any>>();
function importReactModule(url: string): Promise<any> {
  let pending = reactModuleCache.get(url);
  if (!pending) {
    installSharedModuleImportMap();
    pending = import(/* @vite-ignore */ url).catch((err) => {
      reactModuleCache.delete(url);
      throw err;
    });
    reactModuleCache.set(url, pending);
  }
  return pending;
}

class ReactModuleBoundary extends React.Component<{ children?: React.ReactNode }, { error: string }> {
  state = { error: '' };
  static getDerivedStateFromError(error: any) {
    return { error: String(error?.message || error) };
  }
  render() {
    if (this.state.error) return <pre className="unknown">{this.state.error}</pre>;
    return this.props.children as any;
  }
}

// 描述符 {type:"react", module, export?, props?}：动态 import 插件模块并把 intent/t/locale 注入组件 props。
function ReactModuleView({ slotKey, entry, descriptor, ctx, inner }: { slotKey: string; entry: Entry; descriptor: Descriptor; ctx?: any; inner?: React.ReactNode }) {
  const runtime = React.useContext(SurfaceContext);
  const [loaded, setLoaded] = React.useState<any>(null);
  const [error, setError] = React.useState('');
  const storeName = String((descriptor as any).store || entry.store || '');
  const seat = useStore(storeName);
  const moduleUrl = typeof (descriptor as any).module === 'string' ? String((descriptor as any).module) : '';
  const exportName = typeof (descriptor as any).export === 'string' ? String((descriptor as any).export) : 'default';
  React.useEffect(() => {
    let alive = true;
    setLoaded(null);
    setError('');
    if (!moduleUrl) {
      setError('react slot entry has no component module');
      return;
    }
    const url = /^[a-z][a-z0-9+.-]*:/i.test(moduleUrl) ? moduleUrl : String(runtime.moduleBase || '') + moduleUrl;
    importReactModule(url).then((mod) => {
      if (!alive) return;
      const component = exportName === 'default' ? (mod.default ?? mod) : mod[exportName];
      if (typeof component !== 'function' && !(component && typeof component === 'object')) {
        throw new Error('component module has no export: ' + exportName);
      }
      setLoaded({ component });
    }).catch((err) => {
      if (alive) setError(String(err?.message || err));
    });
    return () => { alive = false; };
  }, [moduleUrl, exportName, runtime.moduleBase]);
  if (error) return <pre className="unknown">{error}</pre>;
  if (!loaded) return <div className="text">…</div>;
  const Component = loaded.component;
  const descriptorProps = (descriptor as any).props && typeof (descriptor as any).props === 'object' ? (descriptor as any).props : {};
  // owner props 展开到组件顶层并还原 on* 回调；slot.props 保持为同一份可调用的 owner 视图。
  const owner = hydrateOwnerProps(ctx?.props || {}, slotKey, entry);
  const props = {
    ...descriptorProps,
    ...owner,
    props: descriptorProps,
    owner,
    ownerProps: owner,
    slot: { key: slotKey, props: owner },
    entry: {
      id: entry.id || '', key: entry.key || '', pluginId: entry.pluginId || '',
      registration: entry.registration, order: entry.order ?? 0, priority: entry.priority ?? 0,
    },
    intent: (name: string, payload?: any) => emitIntent(slotKey, entry, String(name), payload),
    emitIntent: (name: string, payload?: any) => emitIntent(slotKey, entry, String(name), payload),
    t: runtime.t,
    locale: runtime.locale,
    storeName,
    store: seat.state,
    storeActions: seat.actions,
    useStore,
    children: inner,
  };
  return <ReactModuleBoundary><Component {...props} /></ReactModuleBoundary>;
}

// 声明式组件描述符是首切片里原生与 React 之间的可序列化边界；未识别的类型显式降级。
function DescriptorView({ slotKey, entry, descriptor, ctx, inner }: { slotKey: string; entry: Entry; descriptor: Descriptor; ctx?: any; inner?: React.ReactNode }) {
  const d = descriptor || { type: 'text', text: '' };
  const runtime = React.useContext(SurfaceContext);
  const storeName = String(d.store || ctx?.storeName || entry?.store || '');
  const seat = useStore(storeName);
  const binding = { ...(ctx || {}), t: runtime.t, locale: runtime.locale, store: seat.state, storeName };
  const t = (value?: string) => interpolate(value, binding);
  switch (d.type) {
    case 'text':
      return (
        <p className={'text' + toneClass(d.tone) + (d.strong ? ' strong' : '') + (d.mono ? ' mono' : '') + (d.size ? ' text-' + d.size : '')}>
          {t(d.text)}
        </p>
      );
    case 'badge':
      return <span className={'badge' + toneClass(d.tone)}>{t(d.text || d.label)}</span>;
    case 'button':
      return (
        <button
          type="button"
          className={'btn ' + (d.style === 'ghost' ? 'ghost' : 'primary')}
          disabled={!!d.disabled}
          onClick={() => {
            if (d.storeAction) {
              if (storeName && seat.actions[d.storeAction]) seat.actions[d.storeAction](d.payload);
              else dispatchStoreAction(storeName, d.storeAction, d.payload);
            } else if (d.intent) {
              emitIntent(slotKey, entry, d.intent, d.payload);
            }
          }}
        >
          {t(d.label || d.text) || d.intent || 'Action'}
        </button>
      );
    case 'stat':
      return (
        <div className="stat">
          <span className="stat-label">{t(d.label || d.text)}</span>
          <strong className="stat-value">{t(d.value)}</strong>
          {d.hint ? <span className="stat-hint">{t(d.hint)}</span> : null}
        </div>
      );
    case 'divider':
      return <div className="divider" />;
    case 'row':
    case 'stack':
      return (
        <div className={d.type === 'row' ? 'desc-row' + (d.gap === 'sm' ? ' tight' : '') : 'desc-stack' + (d.gap === 'sm' ? ' tight' : '')}>
          {(d.children || []).map((child, i) => (
            <DescriptorView key={i} slotKey={slotKey} entry={entry} descriptor={child} ctx={ctx} inner={inner} />
          ))}
        </div>
      );
    case 'card':
      return (
        <article className={'card' + toneClass(d.tone)}>
          {(d.title || d.badge) ? (
            <header className="card-head">
              {d.title ? <h3>{t(d.title)}</h3> : <span />}
              {d.badge ? <span className={'badge' + toneClass(d.tone)}>{t(d.badge)}</span> : null}
            </header>
          ) : null}
          {d.subtitle ? <p className="card-subtitle">{t(d.subtitle)}</p> : null}
          {d.body ? <p className="card-body">{t(d.body)}</p> : null}
          {(d.children || []).map((child, i) => (
            <DescriptorView key={i} slotKey={slotKey} entry={entry} descriptor={child} ctx={ctx} inner={inner} />
          ))}
          {(d.actions && d.actions.length) ? (
            <footer className="card-actions">
              {d.actions.map((action, i) => (
                <button
                  key={i}
                  type="button"
                  className={'btn ' + (action.style === 'ghost' ? 'ghost' : 'primary')}
                  onClick={() => emitIntent(slotKey, entry, action.intent, action.payload)}
                >
                  {t(action.label)}
                </button>
              ))}
            </footer>
          ) : null}
        </article>
      );
    case 'factory': {
      const def = runtime.factories[d.name || ''];
      if (!def) return <pre className="unknown">{JSON.stringify(d, null, 2)}</pre>;
      const factoryStore = String(def.store || d.store || entry?.store || '');
      const fctx = {
        ...(d.props || {}), props: { ...(d.props || {}) }, storeName: factoryStore,
        t: runtime.t, locale: runtime.locale,
      };
      return <DescriptorView slotKey={slotKey} entry={entry} descriptor={def.component} ctx={fctx} inner={inner} />;
    }
    case 'children':
      return <>{inner ?? null}</>;
    case 'react':
      return <ReactModuleView slotKey={slotKey} entry={entry} descriptor={descriptor} ctx={ctx} inner={inner} />;
    default:
      return <pre className="unknown">{JSON.stringify(d, null, 2)}</pre>;
  }
}

function EntryFrame({ slotKey, entry, children }: { slotKey: string; entry: Entry; children: React.ReactNode }) {
  return (
    <div className="entry" data-slot-item data-plugin={entry.pluginId || ''} data-registration={entry.registration}>
      {children}
      <div className="entry-foot">
        <span>{entry.pluginId || '(unknown)'}</span>
        {entry.id ? <span>id={entry.id}</span> : null}
        {entry.key ? <span>key={entry.key}</span> : null}
        <span>p={entry.priority ?? 0}</span>
        {entry.order !== undefined ? <span>o={entry.order}</span> : null}
      </div>
    </div>
  );
}

function EmptySlot() { return <div className="empty">该槽位当前没有已声明的贡献</div>; }

// React list key 使用稳定声明身份（pluginId + slot entry id），不用会随内容更新变化的 registration。
function stableEntryKey(entry: Entry) {
  return (entry.pluginId || '') + '\u001f' + (entry.id || entry.key || '');
}

function KeyedSlot({ slot }: { slot: Slot }) {
  const [selected, setSelected] = React.useState<string>('');
  const keys = slot.entries.map((e) => e.key || '');
  const active = keys.includes(selected) ? selected : (keys[0] || '');
  if (!slot.entries.length) return <EmptySlot />;
  const entry = slot.entries.find((e) => (e.key || '') === active);
  return (
    <div className="keyed">
      <div className="key-tabs" role="tablist">
        {keys.map((k) => (
          <button
            key={k}
            type="button"
            role="tab"
            aria-selected={k === active}
            className={'key-tab' + (k === active ? ' active' : '')}
            onClick={() => setSelected(k)}
          >
            {k || '(empty)'}
          </button>
        ))}
      </div>
      {entry ? (
        <EntryFrame slotKey={slot.key} entry={entry}>
          <DescriptorView slotKey={slot.key} entry={entry} descriptor={entry.component || { type: 'text', text: '' }} ctx={{ props: slot.props || {} }} />
        </EntryFrame>
      ) : <EmptySlot />}
    </div>
  );
}

// chain：按快照中的 priority 顺序尝试选择器，首个命中者当选并注入 matched；全部未命中回退 fallback。
function ChainSlot({ slot }: { slot: Slot }) {
  let elected: Entry | null = null;
  let matched: any = null;
  for (const entry of slot.entries) {
    const result = evalSelect(entry.select, slot.props || {});
    if (result.hit) { elected = entry; matched = result.matched; break; }
  }
  if (!elected) {
    return slot.fallback
      ? <DescriptorView slotKey={slot.key} entry={slot.entries[0] || { registration: 0 }} descriptor={slot.fallback} ctx={{ props: slot.props || {} }} />
      : <EmptySlot />;
  }
  const ctx = { ...(slot.props || {}), matched, props: slot.props || {} };
  return (
    <EntryFrame slotKey={slot.key} entry={elected}>
      <DescriptorView slotKey={slot.key} entry={elected} descriptor={elected.component || { type: 'text', text: '' }} ctx={ctx} />
      <div className="matched" data-matched={JSON.stringify(matched)}>matched={JSON.stringify(matched)}</div>
    </EntryFrame>
  );
}

// hoc：同 (key, id) 只留优先级最高者；命中的精确键层替换同 id 通配层；order 越小越靠外。
function hocLayers(slot: Slot): Entry[] {
  const entryKey = slot.entryKey || '';
  const exactIds = new Set<string>();
  if (entryKey) {
    for (const e of slot.entries) if ((e.key || '') === entryKey) exactIds.add(e.id || '');
  }
  return slot.entries
    .filter((e) => ((e.key || '') === '' ? !exactIds.has(e.id || '') : (e.key || '') === entryKey))
    .slice()
    .sort((a, b) => (a.order ?? 0) - (b.order ?? 0) || (a.priority ?? 0) - (b.priority ?? 0) || a.registration - b.registration);
}

function HocSlot({ slot }: { slot: Slot }) {
  const layers = hocLayers(slot);
  let node: React.ReactNode = slot.content
    ? <DescriptorView slotKey={slot.key} entry={slot.entries[0] || { registration: 0 }} descriptor={slot.content} ctx={{ props: slot.props || {} }} />
    : null;
  for (let i = layers.length - 1; i >= 0; i--) {
    const entry = layers[i];
    const inner = node;
    node = (
      <EntryFrame slotKey={slot.key} entry={entry}>
        <DescriptorView slotKey={slot.key} entry={entry} descriptor={entry.component || { type: 'text', text: '' }} ctx={{ props: slot.props || {}, children: inner }} inner={inner} />
      </EntryFrame>
    );
  }
  return <>{node ?? <EmptySlot />}</>;
}

function SlotSection({ slot, view }: { slot: Slot; view?: string }) {
  const shadowed = slot.shadowed || 0;
  const settingsView = view === 'settings.section' || (view ?? '').startsWith('settings.section#');
  // 座位视图：除 settings.section 外的具名槽位只渲染组件本身，不显示检查器头部与空态。
  const seatView = !!view && !settingsView;
  if (seatView && slot.entries.length === 0) return null;
  return (
    <section className={'slot slot-' + slot.kind} data-slot={slot.key} data-slot-kind={slot.kind}>
      {!seatView && (
      <header className="slot-head">
        <div className="slot-id">
          <span className={'kind kind-' + slot.kind}>{slot.kind}</span>
          <code>{slot.key}</code>
        </div>
        <div className="slot-meta">
          {slot.owner ? <span>owner: {slot.owner}</span> : null}
          <span>declEpoch {slot.declarationEpoch ?? 0}</span>
          {shadowed > 0 ? <span className="shadowed">遮蔽 {shadowed}</span> : null}
        </div>
      </header>
      )}
      <div className="slot-body">
        {slot.kind === 'single' ? (
          slot.entries.length ? (
            <EntryFrame slotKey={slot.key} entry={slot.entries[0]}>
              <DescriptorView slotKey={slot.key} entry={slot.entries[0]} descriptor={slot.entries[0].component || { type: 'text', text: '' }} ctx={{ props: slot.props || {} }} />
            </EntryFrame>
          ) : (seatView ? null : <EmptySlot />)
        ) : slot.kind === 'list' ? (
          slot.entries.length ? slot.entries.map((entry) => (
            settingsView ? (
              <section className="settings-entry" key={stableEntryKey(entry)} data-settings-section={entry.id || ''}>
                <h2 className="settings-entry-title">{entry.title || entry.id || entry.pluginId || ''}</h2>
                <EntryFrame slotKey={slot.key} entry={entry}>
                  <DescriptorView slotKey={slot.key} entry={entry} descriptor={entry.component || { type: 'text', text: '' }} ctx={{ props: slot.props || {} }} />
                </EntryFrame>
              </section>
            ) : (
              <EntryFrame key={stableEntryKey(entry)} slotKey={slot.key} entry={entry}>
                <DescriptorView slotKey={slot.key} entry={entry} descriptor={entry.component || { type: 'text', text: '' }} ctx={{ props: slot.props || {} }} />
              </EntryFrame>
            )
          )) : (seatView ? null : <EmptySlot />)
        ) : slot.kind === 'keyed' ? (
          <KeyedSlot slot={slot} />
        ) : slot.kind === 'chain' ? (
          <ChainSlot slot={slot} />
        ) : (
          <HocSlot slot={slot} />
        )}
      </div>
    </section>
  );
}

function App() {
  const current = React.useSyncExternalStore(subscribe, getState, getState);
  const { snapshot } = current;
  const slots = snapshot.slots || [];
  const view = current.view || '';
  const settingsView = view === 'settings.section' || view.startsWith('settings.section#');
  const seat = view !== '' && !settingsView;
  const embed = view !== '';
  // 视图可为一个槽位名，或用逗号分隔的一组槽位名；`slot#entryId` 只渲染该槽位里 id 匹配的条目（如 settings.section#general）。
  const viewSpecs = view ? view.split(',').filter((k) => k.length > 0).map((spec) => {
    const hash = spec.indexOf('#');
    return hash < 0 ? { key: spec, id: '' } : { key: spec.slice(0, hash), id: spec.slice(hash + 1) };
  }) : [];
  const visibleSlots = viewSpecs.length ? slots.flatMap((slot) => {
    const spec = viewSpecs.find((s) => s.key === slot.key);
    if (!spec) return [];
    if (!spec.id) return [slot];
    const entries = (slot.entries || []).filter((entry) => (entry.id || '') === spec.id);
    return [{ ...slot, entries }];
  }) : slots;
  const entries = slots.reduce((n, s) => n + s.entries.length, 0);
  const isPreview = transport === 'preview';
  const locale = snapshot.locale === 'en' ? 'en' : 'zh';
  const stores: Record<string, StoreDef> = {};
  for (const store of snapshot.stores || []) stores[store.name] = store;
  const factories: Record<string, FactoryDef> = {};
  for (const factory of snapshot.factories || []) factories[factory.name] = factory;
  const runtime = {
    stores, factories, locale, moduleBase: current.moduleBase || '',
    t: MESSAGES[locale] || MESSAGES.zh, dispatchStoreAction,
  };
  return (
    <SurfaceContext.Provider value={runtime}>
    <div className={'surface ' + (isPreview ? 'preview' : 'webview') + (embed ? ' embed' : '') + (seat ? ' seat' : '')} data-surface-view={view}>
      {!embed && (
      <header className="topbar">
        <div className="brand">
          <span className="logo" aria-hidden="true">◇</span>
          <div>
            <h1>DSH-N Slot Surface</h1>
            <p>原生 SlotBroker → WebView2 → React {React.version}</p>
          </div>
        </div>
        <div className="meta">
          <span className="pill">revision {snapshot.revision ?? 0}</span>
          <span className="pill">epoch {snapshot.epoch ?? 0}</span>
          <span className="pill">{slots.length} slots · {entries} entries</span>
          <span className="pill">{locale}</span>
          <span className={'pill transport' + (isPreview ? ' preview' : '')}>{isPreview ? 'preview' : 'WebView2'}</span>
        </div>
      </header>
      )}
      {visibleSlots.length ? (
        <main className="slot-list">
          {visibleSlots.map((slot) => <SlotSection key={slot.key} slot={slot} view={view} />)}
        </main>
      ) : (
        <main className="waiting">
          <div className="waiting-mark">◇</div>
          <h2>等待原生 SlotBroker 推送</h2>
          <p>独立 WebView2 Surface 已就绪；快照通过受控消息桥进入 React 根。</p>
        </main>
      )}
    </div>
    </SurfaceContext.Provider>
  );
}

// 独立测试页预览数据：与 slot_surface_demo.cpp 的声明保持同形，便于无宿主时验证渲染。
const previewSnapshot: Snapshot = {
  protocol: PROTOCOL, revision: 7, epoch: 3, locale: 'zh',
  factories: [
    { name: 'surface.demo.panel', pluginId: 'dsh.surface', store: 'surface.demo.counter', component: {
      type: 'card', tone: 'accent', title: '${t.slotInspector.title}', subtitle: '${t.slotInspector.description}',
      children: [
        { type: 'stat', label: '${t.slots.title}', value: '${store.count}', hint: 'store seat' },
        { type: 'row', gap: 'sm', children: [
          { type: 'button', label: '+1', storeAction: 'increment', style: 'primary' },
          { type: 'button', label: '−1', storeAction: 'decrement', style: 'ghost' }
        ] }
      ]
    } }
  ],
  stores: [
    { name: 'surface.demo.counter', state: { count: 2 }, actions: ['increment', 'decrement'] }
  ],
  slots: [
    {
      key: 'surface.demo.header', kind: 'single', owner: '(built-in:surface-demo)', declarationEpoch: 1, shadowed: 1,
      entries: [{
        registration: 2, pluginId: 'dsh.expressive', priority: 0,
        component: {
          type: 'card', tone: 'accent', badge: 'React 19.3.1',
          title: '离线 React Surface 已接通',
          subtitle: '原生 SlotBroker 解析 → 可序列化快照 → WebView2 独立页面 → React 根渲染',
          body: '本页不依赖 Node、不访问网络：React、ReactDOM 与 jsx-runtime 已预打包进同一份离线 HTML。',
          children: [
            { type: 'row', gap: 'sm', children: [
              { type: 'badge', text: 'single · priority 0 胜出', tone: 'accent' },
              { type: 'badge', text: 'dsh.base 被遮蔽', tone: 'neutral' }
            ] }
          ],
          actions: [
            { label: '重新推送快照', intent: 'surface.refresh', style: 'primary' },
            { label: '查看意图载荷', intent: 'surface.inspect', payload: { slot: 'surface.demo.header' }, style: 'ghost' }
          ]
        }
      }]
    },
    {
      key: 'surface.demo.stats', kind: 'list', owner: '(built-in:surface-demo)', declarationEpoch: 1, shadowed: 0,
      entries: [
        { registration: 3, id: 'react', pluginId: 'dsh.surface', priority: 0, order: 10,
          component: { type: 'stat', label: '预打包 React', value: '19.3.1', hint: 'MIT · 离线资产' } },
        { registration: 4, id: 'slots', pluginId: 'dsh.surface', priority: 0, order: 20,
          component: { type: 'stat', label: '本切片槽位类型', value: '5', hint: 'single / list / keyed / chain / hoc' } },
        { registration: 5, id: 'runtime', pluginId: 'dsh.surface', priority: 0, order: 30,
          component: { type: 'stat', label: '第三方运行时', value: '0', hint: '零 Node 运行时' } }
      ]
    },
    {
      key: 'surface.demo.actions', kind: 'list', owner: '(built-in:surface-demo)', declarationEpoch: 1, shadowed: 0,
      entries: [
        { registration: 6, id: 'inspect', pluginId: 'slot-inspector', priority: 0, order: 10,
          component: { type: 'button', label: '检查槽位树', intent: 'surface.inspect', payload: { scope: 'all' }, style: 'ghost' } },
        { registration: 7, id: 'settings', pluginId: 'dsh.settings', priority: 0, order: 20,
          component: { type: 'button', label: '打开设置', intent: 'surface.open-settings', payload: { page: 'plugins' }, style: 'primary' } }
      ]
    },
    {
      key: 'surface.demo.toolbar', kind: 'keyed', owner: '(built-in:surface-demo)', declarationEpoch: 1, shadowed: 0,
      entries: [
        { registration: 8, key: 'session', pluginId: 'dsh.session', priority: 0,
          component: { type: 'card', title: '会话工具条', subtitle: 'keyed · entryKey = session',
            children: [{ type: 'text', text: '同一 keyed 槽位按 owner 下发的 entryKey 选出一个胜者。', tone: 'neutral' }] } },
        { registration: 9, key: 'settings', pluginId: 'dsh.settings', priority: 0,
          component: { type: 'card', title: '设置工具条', subtitle: 'keyed · entryKey = settings',
            children: [{ type: 'text', text: '当前切片中由 Surface 测试页演示 entryKey 切换；owner 驱动将在后续接入。', tone: 'neutral' }] } }
      ]
    },
    {
      key: 'surface.demo.chain', kind: 'chain', owner: '(built-in:surface-demo)', declarationEpoch: 1, shadowed: 0,
      props: { mode: 'settings', plan: false },
      fallback: { type: 'card', title: '检查槽位树', body: '该槽位当前没有已声明的贡献' },
      entries: [
        { registration: 10, id: 'plan', pluginId: 'dsh.plan', priority: 0, select: { prop: 'mode', equals: 'plan' },
          component: { type: 'card', tone: 'accent', title: '离线 React Surface 已接通', subtitle: 'chain · priority 0 · ${matched}', children: [{ type: 'text', text: '该槽位当前没有已声明的贡献' }] } },
        { registration: 11, id: 'settings', pluginId: 'dsh.settings', priority: 10, select: { prop: 'mode', equals: 'settings' },
          component: { type: 'card', tone: 'accent', title: '会话工具条', subtitle: 'chain · priority 10 · ${matched}', children: [{ type: 'text', text: '原生 SlotBroker → WebView2 → React' }] } },
        { registration: 12, id: 'default', pluginId: 'dsh.base', priority: 20, select: true,
          component: { type: 'card', title: '设置工具条', subtitle: 'chain · priority 20 · ${matched}' } }
      ]
    },
    {
      key: 'surface.demo.hoc', kind: 'hoc', owner: '(built-in:surface-demo)', declarationEpoch: 1, shadowed: 1,
      entryKey: 'settings', props: { surface: 'demo' },
      content: { type: 'text', text: '本页不依赖 Node、不访问网络：React、ReactDOM 与 jsx-runtime 已预打包进同一份离线 HTML。' },
      entries: [
        { registration: 13, id: 'outer', pluginId: 'dsh.base', priority: 0, order: 10,
          component: { type: 'card', title: '检查槽位树', subtitle: 'hoc · wildcard · order 10', children: [{ type: 'children' }] } },
        { registration: 14, id: 'inner', pluginId: 'dsh.settings', priority: 0, order: 20,
          component: { type: 'card', title: '打开设置', subtitle: 'hoc · wildcard · order 20', children: [{ type: 'children' }] } },
        { registration: 15, id: 'inner', key: 'settings', pluginId: 'dsh.expressive', priority: 0, order: 20,
          component: { type: 'card', tone: 'accent', title: '会话工具条', subtitle: 'hoc · entryKey=settings 替换同 id 通配层', children: [{ type: 'children' }] } },
        { registration: 16, id: 'inner', pluginId: 'dsh.base', priority: 20, order: 20,
          component: { type: 'card', title: '设置工具条', subtitle: '被同 id 高优先级层遮蔽', children: [{ type: 'children' }] } }
      ]
    },
    {
      key: 'surface.demo.factory', kind: 'list', owner: '(built-in:surface-demo)', declarationEpoch: 1, shadowed: 0,
      entries: [
        { registration: 17, id: 'panel', pluginId: 'dsh.surface', priority: 0, order: 10, store: 'surface.demo.counter',
          component: { type: 'factory', name: 'surface.demo.panel', props: { surface: 'demo' } } }
      ]
    }
  ]
};

(window as any).__DSH_SURFACE_MODULES__ = modules;
// 在首次动态 import 之前创建 vendor Blob URL 并安装 import map，保证插件按裸标识符解析到同一实例。
for (const [name, source] of Object.entries(__DSH_VENDOR_ESM__ || {})) {
  vendorModuleUrls[name] = URL.createObjectURL(new Blob([source], { type: 'text/javascript' }));
}
installSharedModuleImportMap();
const vendorModulesReady = Promise.all(
  Object.entries(vendorModuleUrls).map(async ([name, url]) => [name, await import(/* @vite-ignore */ url)] as const)
).then((loaded) => {
  for (const [name, mod] of loaded) modules[name] = mod;
  return modules;
});
vendorModulesReady.catch((err) => console.error('shared vendor modules failed', err));
(window as any).__DSH_SURFACE__ = {
  protocol: PROTOCOL,
  transport,
  applySnapshot(snapshot: Snapshot) { return acceptSnapshot(snapshot); },
  applyMessage(message: any) { handleHostMessage(message); },
  requestSnapshot() { postToHost({ type: 'dsh.surface.ready', protocol: PROTOCOL }); },
  getModules() { return modules; },
  modulesReady: vendorModulesReady,
  hooks: { useStore, useTranslate },
  info() { return { protocol: PROTOCOL, react: React.version, transport, vendor: Object.keys(vendorModuleUrls) }; },
};

// 先挂载监听再宣告就绪，避免原生在页面脚本完成前推送的首帧丢失。
const onWebViewMessage = (event: any) => handleHostMessage(event?.data);
if (wv) wv.addEventListener('message', onWebViewMessage);
window.addEventListener('message', (event) => {
  if (event.data && typeof event.data.type === 'string' && event.data.type.startsWith('dsh.surface.')) {
    handleHostMessage(event.data);
  }
});
if (new URLSearchParams(window.location.search).has('demo')) {
  acceptSnapshot(previewSnapshot, 'dark');
}
document.documentElement.dataset.theme = state.theme;
postToHost({ type: 'dsh.surface.ready', protocol: PROTOCOL });

const rootElement = document.getElementById('root');
if (rootElement) ReactDOMClient.createRoot(rootElement).render(<App />);
