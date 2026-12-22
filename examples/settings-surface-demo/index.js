// settings.section 演示插件：在原生设置页「插件设置」分区投放一个真实 React 设置组件。
const demo = dsh.slots.defineStore({
  init: () => ({ enabled: true, clicks: 0 }),
  actions: {
    toggle(draft) { draft.enabled = !draft.enabled; },
    bump(draft, payload) { draft.clicks = (draft.clicks || 0) + Number(payload?.by || 1); }
  }
});

dsh.slots.register({
  name: 'settings.section',
  id: 'settings-surface-demo',
  order: 10,
  title: '设置分区演示',
  titleEn: 'Settings section demo',
  locale: 'settingsSurfaceDemo',
  store: demo,
  props: {
    heading: 'React 设置分区',
    description: '来自脚本插件的 settings.section React 组件，经共享 SlotSurface 在原生设置页内渲染。'
  }
}, 'settings.js');

// 组件 intent 回传走与原生槽位相同的 slot_action 通道。
dsh.slots.onAction(async (slot, action, payload) => {
  if (slot !== 'settings.section' || action !== 'settings.demo') return;
  dsh.log('INFO', `settings.section 交互已回传 count=${payload?.count ?? 0}`);
  dsh.host.toast('React 设置分区交互已回传', 'success');
});

console.log(`[${dsh.pluginId}] settings.section React component registered`);
