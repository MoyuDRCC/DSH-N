# i18n 源数据与生成器

这里保存 DSH-N 界面文案的源数据和生成 `src/ui/theme/*.inc` 的脚本。生成只依赖 Python 3 标准库，不需要 cmake，也不读取 `build/`。

## 数据（data/i18n/）

| 文件 | 字节 | 内容 |
| --- | ---: | --- |
| `rc4_resource.json` | 2,907,838 | dsh-v0.3.0-rc.4（commit `22a53e17f6b4c38096bfa655da76c46f2f9887b3`）的 8 语种 locale 词典：95 个命名空间（94 个 `locale.register` + desktop 主壳）、每语种 5821 个 key。 |
| `ui_i18n_r2_remaining.txt` | 174,953 | DSH-N 自有的 1302 条 `(zh, en)` 源文对。每行 `count<Tab>zh<Tab>en<Tab>location`（CRLF），行序即源文对索引 0..1301。 |
| `translations/{ja,es,fr,de,ru,pt}.json` | 合计 589,095 | 六语种各 1302 条译文，键 `"0"`..`"1301"` 与源文对行序一一对应。 |
| `ui_i18n_r2_aliases.json` | 11,144 | 68 条 DSH-N `(zh, en)` 源文对到 rc.4 `(ns, key)` 的别名；`idx` 与 `count` 是原扫描 pairs 的下标与出现次数，生成器不使用。 |

译文 json 的键是字符串序号；译文值以及源文对里的换行字面量可能是 `\n` 或 `\\n`（一个或两个反斜杠），生成时都会还原为真换行再写成 C++ 字符串字面量。

## 重新生成 inc

在仓库根目录执行（脚本用 `Path(__file__).resolve().parents[2]` 定位仓库，任意工作目录均可）：

```powershell
python tools/i18n/i18n_generate_rc4_resources.py
python tools/i18n/i18n_generate_translations.py
python tools/i18n/i18n_generate_aliases.py
```

| 生成器 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- |
| `i18n_generate_rc4_resources.py` | `data/i18n/rc4_resource.json` | `src/ui/theme/i18n_rc4_resources.inc` | 八语种各输出一段紧凑 JSON，切成单行 raw 字符串常量。LF、单个结尾换行。 |
| `i18n_generate_translations.py` | `data/i18n/ui_i18n_r2_remaining.txt` + `data/i18n/translations/*.json` | `src/ui/theme/i18n_dshn_translations.inc` | 语种序 ja/es/fr/de/ru/pt，各语种内按源文对行序，共 7812 条；LF。 |
| `i18n_generate_aliases.py` | `data/i18n/rc4_resource.json` + `data/i18n/ui_i18n_r2_aliases.json` | `src/ui/theme/i18n_dshn_aliases.inc` | 写出前逐条硬校验六语种目标译文的前后缀符号、空白与占位符集合（`i18n_alias_boundary.py`）；任一不符即退出且不写文件。CRLF。 |

`i18n_alias_boundary.py` 是别名校验的共用模块，`i18n_rc4_lib.py` 是 rc.4 TypeScript locale 静态求值器（dump 脚本的依赖）。

## 从 rc.4 源码重建 rc4_resource.json（可选）

只重新生成 `.inc` 不需要源码检出。若要重建词典数据：

```powershell
$env:DSH_SOURCE_DIR = 'E:/path/to/dsh-v0.3.0-rc.4'
python tools/i18n/i18n_dump_registrations.py
```

`DSH_SOURCE_DIR` 必须指向 dsh-v0.3.0-rc.4（commit `22a53e17f6b4c38096bfa655da76c46f2f9887b3`）的检出根；未设置时默认 `E:/MyWork/Github/dsh`，该目录不是 rc.4 时须显式指定。脚本扫描其中 `packages/`、`apps/` 下非测试 TS/TSX 的 `locale.register(...)` 以及 `apps/desktop/src/locale.ts`，校验八语种键集一致后写 `data/i18n/rc4_resource.json`。

## 当前基线（SHA-256）

| 文件 | SHA-256 |
| --- | --- |
| `data/i18n/rc4_resource.json` | `373b3bc8d3cedcc60de832e4e686a1d6e7d83f9feb9351f9849ab9ed0c9e5da1` |
| `data/i18n/ui_i18n_r2_remaining.txt` | `92f2c3966f38bc5fadf4af33d4639d7b14fdabed81d1a6173f173c4a47e234b0` |
| `data/i18n/ui_i18n_r2_aliases.json` | `ba2a31c319691681defcf3b3c64ab509e328ecc635cb4f6742b4303e211d7041` |
| `src/ui/theme/i18n_rc4_resources.inc`（2,932,835 B） | `62299892b86bdbbf4115f10dbe10c52e3eb8039bfe4ed2f3222f7b4472d7257d` |
| `src/ui/theme/i18n_dshn_translations.inc`（1,395,436 B） | `c4d1305ea21b48054bc220f7050678b40b99642544cc4c88c4210572ec293254` |
| `src/ui/theme/i18n_dshn_aliases.inc`（7,521 B） | `55f7ae521583f3fde5baf7f7dbfd866b788a23e9315dd7e8a666ff51f6a8eb75` |
