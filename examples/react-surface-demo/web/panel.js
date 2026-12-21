import React, { useState } from 'react';
import { jsx, jsxs } from 'react/jsx-runtime';

// 真实 React 组件：Hooks、state、Store seat 与事件都走 Surface 页面内已加载的共享 React 实例。
export default function ReactSurfaceDemoPanel({ props, entry, intent, locale, storeName, useStore }) {
  const [count, setCount] = useState(0);
  const [sent, setSent] = useState(0);
  const seat = useStore(storeName);
  const storeCount = seat.state && typeof seat.state.count === 'number' ? seat.state.count : 0;
  const click = () => {
    const next = count + 1;
    setCount(next);
    setSent(next);
    intent('demo.click', { count: next, from: props.plugin || entry.pluginId });
  };
  const bumpStore = () => {
    const fn = seat.actions && seat.actions.increment;
    if (typeof fn === 'function') fn({ by: 1 });
  };
  return jsxs('section', {
    'data-react-surface-demo': '1',
    style: {
      display: 'flex', flexDirection: 'column', gap: 12,
      padding: 18, border: '1px solid var(--border-strong)', borderRadius: 14,
      background: 'var(--bg-card)', color: 'var(--fg)'
    },
    children: [
      jsx('h2', { style: { margin: 0, fontSize: 18 }, children: props.heading || 'React Surface' }),
      jsx('p', {
        style: { margin: 0, color: 'var(--fg-2)' },
        children: `${entry.pluginId} · ${entry.id} · locale=${locale} · store=${storeName || '-'}`
      }),
      jsxs('div', {
        style: { display: 'flex', alignItems: 'center', gap: 12 },
        children: [
          jsx('button', {
            type: 'button',
            'data-demo-click': '1',
            onClick: click,
            style: {
              padding: '8px 14px', border: 0, borderRadius: 8, cursor: 'pointer',
              background: 'var(--accent)', color: '#06121f', fontWeight: 600
            },
            children: '点击测试'
          }),
          jsx('span', { 'data-demo-count': String(count), children: `React state: ${count} · sent: ${sent}` }),
        ]
      }),
      jsxs('div', {
        style: { display: 'flex', alignItems: 'center', gap: 12 },
        children: [
          jsx('button', {
            type: 'button',
            'data-demo-store': '1',
            onClick: bumpStore,
            style: {
              padding: '8px 14px', border: '1px solid var(--border-strong)', borderRadius: 8, cursor: 'pointer',
              background: 'var(--bg-card-hover)', color: 'var(--fg)', fontWeight: 600
            },
            children: 'Store +1'
          }),
          jsx('span', { 'data-demo-store-count': String(storeCount), children: `defineStore count: ${storeCount}` }),
        ]
      }),
      jsx('small', {
        style: { color: 'var(--fg-3)' },
        children: 'React 19.3.1 · shared react / react-dom / jsx-runtime · WebView2 Slot Surface'
      })
    ]
  });
}
