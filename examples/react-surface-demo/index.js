// React Slot Surface 演示插件：用第二个参数（web_root 相对路径）投放真实 React 组件模块。
const counter = dsh.slots.defineStore({
  init: () => ({ count: 0 }),
  actions: { increment(draft, payload) { draft.count = (draft.count || 0) + Number(payload?.by || 1); } }
});

dsh.slots.register({
  name: 'surface.plugin.page',
  id: 'react-surface-demo',
  order: 10,
  locale: 'reactSurfaceDemo',
  store: counter,
  props: { heading: 'React Surface', plugin: dsh.pluginId }
}, 'panel.js');

// Surface 组件点击回传 intent 后走与原生槽位相同的 slot_action 通道。
dsh.slots.onAction(async (slot, action, payload) => {
  if (slot !== 'surface.plugin.page' || action !== 'demo.click') return;
  const count = payload && typeof payload.count === 'number' ? payload.count : 0;
  await dsh.host.kvSet('clicks', count);
  dsh.log('INFO', `surface demo click #${count}`);
  dsh.host.toast(`React Surface 点击已回传（第 ${count} 次）`, 'success');
});

console.log(`[${dsh.pluginId}] React surface slot registered`);
