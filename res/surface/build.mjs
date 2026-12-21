// 离线构建 DSH-N Slot Surface 单文件页面（开发期工具；产物运行时不依赖 Node）。
// 用法：node res/surface/build.mjs  （可用 DSH_RC4_DIR 指向 rc.4 对照检出）
import { readFileSync, writeFileSync } from 'node:fs';
import { fileURLToPath, pathToFileURL } from 'node:url';
import path from 'node:path';

const here = path.dirname(fileURLToPath(import.meta.url));
const rc4 = process.env.DSH_RC4_DIR || 'E:/MyWork/Github/dsh';
const pnpm = path.join(rc4, 'node_modules', '.pnpm');
const reactRoot = path.join(pnpm, 'react@19.3.1', 'node_modules', 'react');
const reactDomRoot = path.join(pnpm, 'react-dom@19.3.1_react@19.3.1', 'node_modules', 'react-dom');
const esbuildEntry = process.env.ESBUILD_JS || path.join(pnpm, 'esbuild@0.28.2', 'node_modules', 'esbuild', 'lib', 'main.js');
const esbuild = await import(pathToFileURL(esbuildEntry).href);

const result = await esbuild.build({
  entryPoints: [path.join(here, 'src', 'app.tsx')],
  bundle: true,
  write: false,
  format: 'iife',
  platform: 'browser',
  target: ['chrome120'],
  minify: true,
  legalComments: 'inline',
  jsx: 'automatic',
  define: { 'process.env.NODE_ENV': '"production"' },
  alias: {
    'react/jsx-runtime': path.join(reactRoot, 'jsx-runtime.js'),
    'react/jsx-dev-runtime': path.join(reactRoot, 'jsx-dev-runtime.js'),
    'react-dom/client': path.join(reactDomRoot, 'client.js'),
    'react-dom': path.join(reactDomRoot, 'index.js'),
    react: path.join(reactRoot, 'index.js'),
  },
  logLevel: 'warning',
});

const js = result.outputFiles.find((f) => f.path.endsWith('.js') || f.path === '<stdout>')?.text || '';
const css = readFileSync(path.join(here, 'src', 'surface.css'), 'utf8');
const template = readFileSync(path.join(here, 'src', 'index.template.html'), 'utf8');
const html = template
  .replace('/*__SURFACE_CSS__*/', () => css)
  .replace('/*__SURFACE_JS__*/', () => js.replace(/<\/script/gi, '<\\/script'));
writeFileSync(path.join(here, 'surface.html'), html, 'utf8');
console.log('surface.html', Buffer.byteLength(html), 'bytes');
