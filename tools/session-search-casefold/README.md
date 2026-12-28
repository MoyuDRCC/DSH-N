# session search Unicode 表生成器

`generate.mjs` 生成 `src/compat/session_search_casefold.inc` 与 `src/compat/session_search_unicode_ranges.inc`：

- case folding 使用上游 `unicode-case-folding@2.1.0` 的真实 `lookupFolding` 映射（CaseFolding.txt 的 C+F 结果，版本 18.0.0），未自制简化表。
- 词字符 `[\p{L}\p{N}\p{M}_]` 与 CJK 脚本区间由 Node 24 的 Unicode 正则属性数据生成（Unicode 17.0）。

运行（默认从 `DSH_SOURCE_DIR` 或 `E:/MyWork/Github/dsh` 定位依赖）：

```sh
node tools/session-search-casefold/generate.mjs [上游仓库路径]
```

输出文件需一并提交；运行时归一化由 bundled quickjs-ng 的 `unicode_normalize`（NFC/NFKC）完成。
