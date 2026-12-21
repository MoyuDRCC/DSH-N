import * as React from 'react';
import * as ReactDOMClient from 'react-dom/client';
import * as JsxRuntime from 'react/jsx-runtime';

// Surface 内共享模块表：后续 React 插件按这些标识符直接使用已随产品发布的实例。
const modules = Object.freeze({
  react: React,
  'react-dom/client': ReactDOMClient,
  'react/jsx-runtime': JsxRuntime,
});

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
};

type Entry = {
  registration: number;
  id?: string;
  key?: string;
  pluginId?: string;
  priority?: number;
  order?: number;
  component?: Descriptor;
};
type Slot = {
  key: string;
  kind: 'single' | 'list' | 'keyed';
  owner?: string;
  declarationEpoch?: number;
  shadowed?: number;
  entries: Entry[];
};
type Snapshot = { protocol?: number; revision?: number; epoch?: number; slots: Slot[] };
type SurfaceState = { snapshot: Snapshot; theme: 'dark' | 'light'; updatedAt: number };

const emptySnapshot: Snapshot = { protocol: PROTOCOL, revision: 0, epoch: 0, slots: [] };
const initialState: SurfaceState = { snapshot: emptySnapshot, theme: 'dark', updatedAt: 0 };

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
function acceptSnapshot(incoming: Snapshot, theme?: 'dark' | 'light') {
  const nextRevision = Number(incoming?.revision ?? 0);
  const currentRevision = Number(state.snapshot?.revision ?? 0);
  if (nextRevision <= currentRevision) {
    if (theme && theme !== state.theme) setState({ theme });
    return false;
  }
  setState({ snapshot: incoming, ...(theme ? { theme } : {}) });
  return true;
}

function handleHostMessage(raw: any) {
  if (!raw || typeof raw !== 'object') return;
  const message = raw as any;
  if (message.type === 'dsh.surface.snapshot' && message.snapshot) {
    acceptSnapshot(message.snapshot, message.theme === 'light' ? 'light' : 'dark');
  } else if (message.type === 'dsh.surface.theme') {
    setState({ theme: message.theme === 'light' ? 'light' : 'dark' });
  } else if (message.type === 'dsh.surface.ready-request') {
    postToHost({ type: 'dsh.surface.ready', protocol: PROTOCOL });
  }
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

function toneClass(tone?: string) { return tone ? ' tone-' + tone : ''; }

// 声明式组件描述符是首切片里原生与 React 之间的可序列化边界；未识别的类型显式降级。
function DescriptorView({ slotKey, entry, descriptor }: { slotKey: string; entry: Entry; descriptor: Descriptor }) {
  const d = descriptor || { type: 'text', text: '' };
  switch (d.type) {
    case 'text':
      return (
        <p className={'text' + toneClass(d.tone) + (d.strong ? ' strong' : '') + (d.mono ? ' mono' : '') + (d.size ? ' text-' + d.size : '')}>
          {d.text || ''}
        </p>
      );
    case 'badge':
      return <span className={'badge' + toneClass(d.tone)}>{d.text || d.label || ''}</span>;
    case 'button':
      return (
        <button
          type="button"
          className={'btn ' + (d.style === 'ghost' ? 'ghost' : 'primary')}
          disabled={!!d.disabled}
          onClick={() => d.intent && emitIntent(slotKey, entry, d.intent, d.payload)}
        >
          {d.label || d.text || d.intent || 'Action'}
        </button>
      );
    case 'stat':
      return (
        <div className="stat">
          <span className="stat-label">{d.label || d.text || ''}</span>
          <strong className="stat-value">{d.value || ''}</strong>
          {d.hint ? <span className="stat-hint">{d.hint}</span> : null}
        </div>
      );
    case 'divider':
      return <div className="divider" />;
    case 'row':
    case 'stack':
      return (
        <div className={d.type === 'row' ? 'desc-row' + (d.gap === 'sm' ? ' tight' : '') : 'desc-stack' + (d.gap === 'sm' ? ' tight' : '')}>
          {(d.children || []).map((child, i) => (
            <DescriptorView key={i} slotKey={slotKey} entry={entry} descriptor={child} />
          ))}
        </div>
      );
    case 'card':
      return (
        <article className={'card' + toneClass(d.tone)}>
          {(d.title || d.badge) ? (
            <header className="card-head">
              {d.title ? <h3>{d.title}</h3> : <span />}
              {d.badge ? <span className={'badge' + toneClass(d.tone)}>{d.badge}</span> : null}
            </header>
          ) : null}
          {d.subtitle ? <p className="card-subtitle">{d.subtitle}</p> : null}
          {d.body ? <p className="card-body">{d.body}</p> : null}
          {(d.children || []).map((child, i) => (
            <DescriptorView key={i} slotKey={slotKey} entry={entry} descriptor={child} />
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
                  {action.label}
                </button>
              ))}
            </footer>
          ) : null}
        </article>
      );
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
          <DescriptorView slotKey={slot.key} entry={entry} descriptor={entry.component || { type: 'text', text: '' }} />
        </EntryFrame>
      ) : <EmptySlot />}
    </div>
  );
}

function SlotSection({ slot }: { slot: Slot }) {
  const shadowed = slot.shadowed || 0;
  return (
    <section className={'slot slot-' + slot.kind} data-slot={slot.key} data-slot-kind={slot.kind}>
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
      <div className="slot-body">
        {slot.kind === 'single' ? (
          slot.entries.length ? (
            <EntryFrame slotKey={slot.key} entry={slot.entries[0]}>
              <DescriptorView slotKey={slot.key} entry={slot.entries[0]} descriptor={slot.entries[0].component || { type: 'text', text: '' }} />
            </EntryFrame>
          ) : <EmptySlot />
        ) : slot.kind === 'list' ? (
          slot.entries.length ? slot.entries.map((entry) => (
            <EntryFrame key={entry.registration} slotKey={slot.key} entry={entry}>
              <DescriptorView slotKey={slot.key} entry={entry} descriptor={entry.component || { type: 'text', text: '' }} />
            </EntryFrame>
          )) : <EmptySlot />
        ) : (
          <KeyedSlot slot={slot} />
        )}
      </div>
    </section>
  );
}

function App() {
  const current = React.useSyncExternalStore(subscribe, getState, getState);
  const { snapshot } = current;
  const slots = snapshot.slots || [];
  const entries = slots.reduce((n, s) => n + s.entries.length, 0);
  const isPreview = transport === 'preview';
  return (
    <div className={'surface ' + (isPreview ? 'preview' : 'webview')}>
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
          <span className={'pill transport' + (isPreview ? ' preview' : '')}>{isPreview ? 'preview' : 'WebView2'}</span>
        </div>
      </header>
      {slots.length ? (
        <main className="slot-list">
          {slots.map((slot) => <SlotSection key={slot.key} slot={slot} />)}
        </main>
      ) : (
        <main className="waiting">
          <div className="waiting-mark">◇</div>
          <h2>等待原生 SlotBroker 推送</h2>
          <p>独立 WebView2 Surface 已就绪；快照通过受控消息桥进入 React 根。</p>
        </main>
      )}
    </div>
  );
}

// 独立测试页预览数据：与 slot_surface_demo.cpp 的声明保持同形，便于无宿主时验证渲染。
const previewSnapshot: Snapshot = {
  protocol: PROTOCOL, revision: 7, epoch: 3,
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
          component: { type: 'stat', label: '本切片槽位类型', value: '3', hint: 'single / list / keyed' } },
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
    }
  ]
};

(window as any).__DSH_SURFACE_MODULES__ = modules;
(window as any).__DSH_SURFACE__ = {
  protocol: PROTOCOL,
  transport,
  applySnapshot(snapshot: Snapshot) { return acceptSnapshot(snapshot); },
  applyMessage(message: any) { handleHostMessage(message); },
  requestSnapshot() { postToHost({ type: 'dsh.surface.ready', protocol: PROTOCOL }); },
  getModules() { return modules; },
  info() { return { protocol: PROTOCOL, react: React.version, transport }; },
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
