import React, { useState } from 'react';
import { jsx, jsxs } from 'react/jsx-runtime';

// 原生设置页「插件设置」分区的真实 React 设置组件：本地 state、Store seat 与 intent 都经共享 Surface 运行。
export default function SettingsSurfaceDemo({ props, entry, intent, locale, storeName, useStore }) {
  const [enabled, setEnabled] = useState(true);
  const [count, setCount] = useState(0);
  const seat = useStore(storeName);
  const storeEnabled = Boolean(seat.state && seat.state.enabled);
  const storeClicks = seat.state && typeof seat.state.clicks === 'number' ? seat.state.clicks : 0;
  const click = () => {
    const next = count + 1;
    setCount(next);
    intent('settings.demo', { count: next, from: entry.pluginId });
  };
  const toggleStore = () => {
    const fn = seat.actions && seat.actions.toggle;
    if (typeof fn === 'function') fn({});
  };
  const bumpStore = () => {
    const fn = seat.actions && seat.actions.bump;
    if (typeof fn === 'function') fn({ by: 1 });
  };
  const rowStyle = { display: 'flex', alignItems: 'center', gap: 12, flexWrap: 'wrap' };
  const buttonStyle = {
    padding: '7px 13px', border: 0, borderRadius: 8, cursor: 'pointer',
    background: 'var(--accent)', color: '#06121f', fontWeight: 600
  };
  const ghostStyle = {
    ...buttonStyle, background: 'var(--bg-card-hover)', color: 'var(--fg)', border: '1px solid var(--border-strong)'
  };
  return jsxs('section', {
    'data-settings-demo': '1',
    style: {
      display: 'flex', flexDirection: 'column', gap: 12, padding: 16,
      border: '1px solid var(--border-strong)', borderRadius: 12, background: 'var(--bg-card)', color: 'var(--fg)'
    },
    children: [
      jsx('h2', { style: { margin: 0, fontSize: 17 }, children: props.heading || 'React 设置分区' }),
      jsx('p', { style: { margin: 0, color: 'var(--fg-2)' }, children: props.description || '' }),
      jsx('p', {
        style: { margin: 0, color: 'var(--fg-3)', fontSize: 11.5, fontFamily: "'Cascadia Code', 'Consolas', monospace" },
        children: `${entry.pluginId} · ${entry.id} · locale=${locale} · store=${storeName || '-'}`
      }),
      jsxs('div', {
        style: rowStyle,
        children: [
          jsx('button', {
            type: 'button', 'data-settings-toggle': '1', style: buttonStyle,
            onClick: () => setEnabled((value) => !value),
            children: '切换本地开关'
          }),
          jsx('span', { 'data-settings-toggle-state': String(enabled), children: `本地开关：${enabled ? '已启用' : '已停用'}` }),
        ]
      }),
      jsxs('div', {
        style: rowStyle,
        children: [
          jsx('button', { type: 'button', 'data-settings-click': '1', style: buttonStyle, onClick: click, children: '点击并回传意图' }),
          jsx('span', { 'data-settings-count': String(count), children: `React state: ${count}` }),
        ]
      }),
      jsxs('div', {
        style: rowStyle,
        children: [
          jsx('button', { type: 'button', 'data-settings-store-toggle': '1', style: ghostStyle, onClick: toggleStore, children: 'Store 开关' }),
          jsx('button', { type: 'button', 'data-settings-store-bump': '1', style: ghostStyle, onClick: bumpStore, children: 'Store +1' }),
          jsx('span', {
            'data-settings-store-state': `${storeEnabled}:${storeClicks}`,
            children: `defineStore：${storeEnabled ? '已启用' : '已停用'} · clicks=${storeClicks}`
          }),
        ]
      }),
      jsx('small', { style: { color: 'var(--fg-3)' }, children: 'settings.section · React 19.3.1 · shared SlotSurface / SlotBroker · WebView2' })
    ]
  });
}
