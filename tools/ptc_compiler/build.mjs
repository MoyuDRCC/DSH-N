// 使用 esbuild 将 entry.mjs 打包为单文件压缩脚本，供 CMake EmbedBinary 静态嵌入二进制
import { build } from 'esbuild';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const outFile = resolve(here, '../../res/ptc/ptc_ts_compiler.min.js');

await build({
  entryPoints: [resolve(here, 'entry.mjs')],
  bundle: true,
  minify: true,
  format: 'iife',
  target: ['es2020'],
  platform: 'neutral',
  mainFields: ['module', 'main'],
  outfile: outFile,
});

console.log(`Built ${outFile}`);
