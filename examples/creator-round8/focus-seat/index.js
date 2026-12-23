// 专注座位插件：把同一个专注计时组件注册到两个主 UI React 座位。
dsh.slots.register({
  name: 'conversation.input.right',
  id: 'focus-seat-input-right',
  order: 10,
  props: { variant: 'compact' }
}, 'focus.js');

dsh.slots.register({
  name: 'conversation.chat.turnTail',
  id: 'focus-seat-turn-tail',
  order: 10,
  props: { variant: 'card' }
}, 'focus.js');

// 组件点击回传 intent 后，把当前状态写入插件独立 KV。
dsh.slots.onAction(async (slot, action, payload) => {
  if (!action.startsWith('focus.')) return;
  const record = {
    slot,
    action,
    running: Boolean(payload && payload.running),
    remaining: payload && typeof payload.remaining === 'number' ? payload.remaining : 0,
    updatedAt: new Date().toISOString()
  };
  await dsh.host.kvSet('focusState', record);
  dsh.log('INFO', `${action} -> ${record.remaining}s running=${record.running}`);
});

console.log(`[${dsh.pluginId}] focus-seat registered in input.right + turnTail`);
