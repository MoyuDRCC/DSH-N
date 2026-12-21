// 向 React Slot Surface 主页面投放真实 React 组件模块。
dsh.slots.register({
  name: 'surface.plugin.page',
  id: 'creator-react-counter',
  order: 20,
  props: { heading: 'Creator React Counter' }
}, 'panel.js');

// 接收组件点击回传的 intent，落盘计数并弹出原生 Toast。
dsh.slots.onAction(async (slot, action, payload) => {
  if (slot !== 'surface.plugin.page' || action !== 'counter.bump') return;
  const count = payload && typeof payload.count === 'number' ? payload.count : 0;
  await dsh.host.kvSet('counter', count);
  dsh.host.toast(`计数器已更新：${count}`, 'success');
  console.log(`[${dsh.pluginId}] counter bumped to ${count}`);
});

console.log(`[${dsh.pluginId}] React counter slot registered`);
