// Creator 网关仪表盘后端：向 WebView 页面提供真实 Host API 聚合数据
const PLUGIN_ID = 'creator-gateway-dashboard';

// 聚合主题、语言、会话、工作区与 KV 计数，全部来自真实 Host API
dsh.ui.handle('dashboard_snapshot', async () => {
  const [theme, locale, sessions, workspaces, count] = await Promise.all([
    dsh.host.getTheme(),
    dsh.host.getLocale(),
    dsh.host.listSessions({}),
    dsh.host.listWorkspaces(),
    dsh.host.kvGet('refreshCount')
  ]);
  return {
    pluginId: PLUGIN_ID,
    runtime: { theme: dsh.theme, lang: dsh.lang },
    hostTheme: theme,
    hostLocale: locale,
    activeSession: sessions.activeSessionId || null,
    sessionCount: Array.isArray(sessions.sessions) ? sessions.sessions.length : 0,
    sessionTitles: (sessions.sessions || []).slice(0, 5).map((s) => s.title || s.id),
    workspaceCount: Array.isArray(workspaces.workspaces) ? workspaces.workspaces.length : 0,
    activeWorkspacePath: workspaces.activeWorkspacePath || null,
    refreshCount: count.found ? count.value : 0,
    sampledAt: new Date().toISOString()
  };
});

// 每次页面刷新时递增并持久化计数
dsh.ui.handle('bump_refresh', async () => {
  const prev = await dsh.host.kvGet('refreshCount');
  const next = (prev.found && typeof prev.value === 'number' ? prev.value : 0) + 1;
  await dsh.host.kvSet('refreshCount', next);
  return { refreshCount: next };
});

console.log(`[${PLUGIN_ID}] initialized, theme=${dsh.theme}, lang=${dsh.lang}`);
