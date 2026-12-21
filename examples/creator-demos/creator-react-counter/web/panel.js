import React, { useState } from 'react';
import { jsx, jsxs } from 'react/jsx-runtime';

// 共享 React 实例上的计数器组件：点击按钮先更新本地状态，再回传 intent。
export default function CreatorReactCounterPanel({ props, entry, intent }) {
  const [count, setCount] = useState(0);
  const bump = () => {
    const next = count + 1;
    setCount(next);
    intent('counter.bump', { count: next });
  };
  return jsxs('section', {
    'data-creator-react-counter': '1',
    style: {
      display: 'flex', flexDirection: 'column', gap: 12,
      padding: 18, border: '1px solid var(--border-strong)', borderRadius: 14,
      background: 'var(--bg-card)', color: 'var(--fg)'
    },
    children: [
      jsx('h2', { style: { margin: 0, fontSize: 18 }, children: props.heading }),
      jsx('p', {
        style: { margin: 0, color: 'var(--fg-2)' },
        children: `${entry.pluginId} · ${entry.id}`
      }),
      jsxs('div', {
        style: { display: 'flex', alignItems: 'center', gap: 12 },
        children: [
          jsx('button', {
            type: 'button',
            'data-counter-bump': '1',
            onClick: bump,
            style: {
              padding: '8px 14px', border: 0, borderRadius: 8, cursor: 'pointer',
              background: 'var(--accent)', color: '#06121f', fontWeight: 600
            },
            children: '+1'
          }),
          jsx('span', {
            'data-counter-value': String(count),
            children: `计数：${count}`
          })
        ]
      })
    ]
  });
}
