import React from 'react';

// Lab Board 面板（纯 ESM，无 JSX）：显示启动时从 KV 读到的计数，+1 后回传 intent 写回 KV。
export default function LabBoardPanel({ props, entry, intent }) {
  const [count, setCount] = React.useState(props && typeof props.initialCount === 'number' ? props.initialCount : 0);

  const bump = () => {
    const next = count + 1;
    setCount(next);
    intent('lab.bump', { count: next });
  };

  return React.createElement(
    'section',
    {
      'data-lab-board': '1',
      style: {
        display: 'flex',
        flexDirection: 'column',
        gap: 12,
        padding: 18,
        borderRadius: 14,
        border: '1px solid var(--dsh-border-card, #d0d7de)',
        background: 'var(--dsh-bg-surface, #ffffff)',
        color: 'var(--dsh-text-primary, #1f2328)',
        fontFamily: 'Segoe UI, Microsoft YaHei, sans-serif'
      }
    },
    React.createElement('h2', { style: { margin: 0, fontSize: 18 } }, props && props.heading ? props.heading : 'Lab Board'),
    React.createElement('p', { style: { margin: 0, color: 'var(--dsh-text-secondary, #57606a)', fontSize: 12 } }, `${entry.pluginId} · ${entry.id}`),
    React.createElement(
      'div',
      { style: { display: 'flex', alignItems: 'center', gap: 12 } },
      React.createElement(
        'button',
        {
          type: 'button',
          'data-lab-bump': '1',
          onClick: bump,
          style: {
            padding: '8px 14px',
            border: 0,
            borderRadius: 8,
            cursor: 'pointer',
            background: 'var(--dsh-accent, #0969da)',
            color: '#ffffff',
            fontWeight: 600
          }
        },
        '+1'
      ),
      React.createElement('span', { 'data-lab-count': String(count) }, `计数：${count}`)
    )
  );
}
