// 实验室面板插件：React 面板显示 KV 计数，/lab 命令与只读工具读取同一计数。
const KEY = 'count';

// 读取 KV 中的计数，缺省为 0。
async function readCount() {
  const prev = await dsh.host.kvGet(KEY);
  return prev.found && typeof prev.value === 'number' ? prev.value : 0;
}

// 启动时读取已保存计数，并注册 React 面板（surface.plugin.page）。
(async () => {
  const initialCount = await readCount();
  dsh.slots.register({
    name: 'surface.plugin.page',
    id: 'lab-board',
    order: 10,
    props: { heading: 'Lab Board', initialCount }
  }, 'panel.js');
  console.log(`[${dsh.pluginId}] lab-board panel registered, initialCount=${initialCount}`);
})();

// 面板按钮回传计数，写入 KV 并弹出 Toast。
dsh.slots.onAction(async (slot, action, payload) => {
  if (slot !== 'surface.plugin.page' || action !== 'lab.bump') return;
  const count = payload && typeof payload.count === 'number' ? payload.count : 0;
  await dsh.host.kvSet(KEY, count);
  dsh.host.toast(`Lab 计数已更新：${count}`, 'success');
  dsh.log('INFO', `lab counter bumped to ${count}`);
});

// 动态斜杠命令 /lab：返回 KV 中的当前计数。
dsh.commands.add('lab', async () => {
  const count = await readCount();
  return { kind: 'handled', message: `Lab 当前计数：${count}` };
});

// 只读工具：供 Agent 读取同一计数。
dsh.tools.add(
  { name: 'lab_status', description: '读取 Lab Board 当前计数', readOnly: true },
  async () => ({ count: await readCount(), plugin: dsh.pluginId })
);
