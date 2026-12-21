// Creator 快捷操作演示插件：声明式原生槽位、动态命令、MCP 工具与 KV 计数
const PLUGIN_ID = 'creator-quick-actions';

// 注册原生声明式槽位：顶部标签与输入区按钮
dsh.slots.register({
  name: 'chat.header_bar',
  id: 'creator-quick-actions-tab',
  title: '快捷操作',
  icon: 'bolt',
  tooltip: 'Creator 快捷操作示例',
  badge: 'demo',
  active: false,
  closable: false
});

dsh.slots.register({
  name: 'composer.actions',
  id: 'creator-quick-action',
  slot: 'composer',
  labelZh: '快捷操作',
  labelEn: 'Quick Actions',
  icon: 'sparkle',
  actionId: 'quick_action_click'
});

// 统计点击次数并写入插件独立 KV
async function bumpCount() {
  const prev = await dsh.host.kvGet('clickCount');
  const next = (prev.found && typeof prev.value === 'number' ? prev.value : 0) + 1;
  await dsh.host.kvSet('clickCount', next);
  return next;
}

// 槽位按钮点击与顶部标签点击共用计数逻辑
dsh.slots.onAction(async (slot, action, payload) => {
  if (slot === 'composer.actions' && action === 'quick_action_click') {
    const count = await bumpCount();
    dsh.host.toast(`快捷操作已触发 ${count} 次`, 'info');
  }
  if (slot === 'chat.header_bar' && action === 'tab_click') {
    const count = await bumpCount();
    dsh.host.toast(`快捷操作标签点击（累计 ${count} 次）`, 'info');
  }
});

// 动态斜杠命令 /quick-actions
dsh.commands.add('quick-actions', async (inv) => {
  const count = await bumpCount();
  return {
    kind: 'handled',
    message: `Creator 快捷操作已执行（参数：${inv.args || '无'}，累计 ${count} 次）`
  };
});

// 暴露一个只读 MCP 工具供 Agent 调用
dsh.tools.add(
  {
    name: 'quick_status',
    description: '读取 Creator 快捷操作插件的点击计数',
    readOnly: true
  },
  async () => {
    const prev = await dsh.host.kvGet('clickCount');
    return {
      plugin: PLUGIN_ID,
      clickCount: prev.found ? prev.value : 0,
      theme: dsh.theme,
      lang: dsh.lang
    };
  }
);

console.log(`[${PLUGIN_ID}] initialized, theme=${dsh.theme}, lang=${dsh.lang}`);
