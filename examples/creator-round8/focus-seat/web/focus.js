import React from 'react';

const TOTAL_SECONDS = 25 * 60;

function formatTime(total) {
  const m = Math.floor(total / 60);
  const s = total % 60;
  return `${String(m).padStart(2, '0')}:${String(s).padStart(2, '0')}`;
}

// 专注计时组件（纯 ESM，无 JSX）：25:00 倒计时，支持开始/暂停与重置，点击回传 intent。
export default function FocusSeat({ props, slot, intent }) {
  const [remaining, setRemaining] = React.useState(TOTAL_SECONDS);
  const [running, setRunning] = React.useState(false);
  const compact = (props && props.variant) === 'compact';

  // running 为 true 时每秒递减，归零自动停止。
  React.useEffect(() => {
    if (!running) return undefined;
    const timer = setInterval(() => {
      setRemaining((prev) => {
        if (prev <= 1) {
          setRunning(false);
          return 0;
        }
        return prev - 1;
      });
    }, 1000);
    return () => clearInterval(timer);
  }, [running]);

  const toggle = () => {
    const nextRunning = !running;
    setRunning(nextRunning);
    intent('focus.toggle', { slot, running: nextRunning, remaining });
  };

  const reset = () => {
    setRunning(false);
    setRemaining(TOTAL_SECONDS);
    intent('focus.reset', { slot, running: false, remaining: TOTAL_SECONDS });
  };

  const shell = {
    display: 'inline-flex',
    alignItems: 'center',
    gap: 8,
    padding: compact ? '3px 8px' : '10px 14px',
    borderRadius: 10,
    border: '1px solid var(--dsh-border-card, #d0d7de)',
    background: 'var(--dsh-bg-surface, #ffffff)',
    color: 'var(--dsh-text-primary, #1f2328)',
    fontFamily: 'Segoe UI, Microsoft YaHei, sans-serif',
    fontSize: compact ? 12 : 13,
    lineHeight: '18px'
  };

  const timeStyle = {
    fontVariantNumeric: 'tabular-nums',
    fontWeight: 700,
    color: running ? 'var(--dsh-accent, #0969da)' : 'var(--dsh-text-primary, #1f2328)'
  };

  const buttonStyle = {
    padding: compact ? '1px 8px' : '4px 10px',
    borderRadius: 6,
    border: '1px solid var(--dsh-border-card, #d0d7de)',
    background: 'var(--dsh-bg-subtle, #f6f8fa)',
    color: 'var(--dsh-text-primary, #1f2328)',
    fontSize: compact ? 12 : 13,
    cursor: 'pointer'
  };

  return React.createElement(
    'div',
    { 'data-focus-seat': slot, style: shell },
    React.createElement('span', { style: { fontWeight: 600 } }, '专注'),
    React.createElement('span', { 'data-focus-time': String(remaining), style: timeStyle }, formatTime(remaining)),
    React.createElement('button', { type: 'button', 'data-focus-toggle': '1', onClick: toggle, style: buttonStyle }, running ? '暂停' : '开始'),
    React.createElement('button', { type: 'button', 'data-focus-reset': '1', onClick: reset, style: buttonStyle }, '重置')
  );
}
