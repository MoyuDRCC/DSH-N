// 离线构建 DSH-N Slot Surface 单文件页面（开发期工具；产物运行时不依赖 Node）。
// 用法：node res/surface/build.mjs  （可用 DSH_RC4_DIR 指向 rc.4 对照检出）
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { fileURLToPath, pathToFileURL } from 'node:url';
import path from 'node:path';

const here = path.dirname(fileURLToPath(import.meta.url));
const rc4 = process.env.DSH_RC4_DIR || 'E:/MyWork/Github/dsh';
const pnpm = path.join(rc4, 'node_modules', '.pnpm');
const reactRoot = path.join(pnpm, 'react@19.3.1', 'node_modules', 'react');
const reactDomRoot = path.join(pnpm, 'react-dom@19.3.1_react@19.3.1', 'node_modules', 'react-dom');
const esbuildEntry = process.env.ESBUILD_JS || path.join(pnpm, 'esbuild@0.28.2', 'node_modules', 'esbuild', 'lib', 'main.js');
const esbuild = await import(pathToFileURL(esbuildEntry).href);
const reactVirtualRoot = path.join(pnpm, '@tanstack+react-virtual@3.1_04f016fc2f4db5b96c554fa85fcbd7b7', 'node_modules', '@tanstack', 'react-virtual');
const virtualCoreRoot = path.join(pnpm, '@tanstack+virtual-core@3.17.8', 'node_modules', '@tanstack', 'virtual-core');

// 共享模块表里的两个 TanStack 包各自预编译为浏览器 ESM：react-virtual 外置 react / react-dom / virtual-core，
// 由运行时 import map 指回同一份共享实例，避免插件重复打包 React。
const vendorDir = path.join(here, 'vendor');
mkdirSync(vendorDir, { recursive: true });
const vendorSources = {};
for (const spec of [
  { name: '@tanstack/virtual-core', file: 'virtual-core.esm.js', root: virtualCoreRoot, external: [] },
  { name: '@tanstack/react-virtual', file: 'react-virtual.esm.js', root: reactVirtualRoot, external: ['react', 'react-dom', '@tanstack/virtual-core'] },
]) {
  const bundle = await esbuild.build({
    entryPoints: [path.join(spec.root, 'dist', 'esm', 'index.js')],
    bundle: true,
    write: false,
    format: 'esm',
    platform: 'browser',
    target: ['chrome120'],
    minify: true,
    legalComments: 'inline',
    define: { 'process.env.NODE_ENV': '"production"' },
    external: spec.external,
    logLevel: 'warning',
  });
  const text = bundle.outputFiles[0].text;
  vendorSources[spec.name] = text;
  writeFileSync(path.join(vendorDir, spec.file), text, 'utf8');
}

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
  define: { 'process.env.NODE_ENV': '"production"', __DSH_VENDOR_ESM__: JSON.stringify(vendorSources) },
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