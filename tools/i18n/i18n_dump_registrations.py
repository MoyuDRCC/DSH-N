"""从 rc.4 源码检出重新抽取 8 语种 locale 词典，写出 data/i18n/rc4_resource.json。

用法（仓库根目录）：
    $env:DSH_SOURCE_DIR = "E:/MyWork/Github/dsh"   # 可选；须指向 rc.4 检出
    python tools/i18n/i18n_dump_registrations.py

DSH_SOURCE_DIR 未设置时默认 E:/MyWork/Github/dsh。脚本扫描该检出的 packages/ 与 apps/
下除 tests 外的 TS 文件里的 locale.register(...) 注册，并读取 apps/desktop/src/locale.ts
的 Desktop 主壳词典；校验 8 语种键集一致后写出紧凑 JSON。
"""
import hashlib
import json
import os
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import i18n_rc4_lib as L

SOURCE = Path(os.environ.get("DSH_SOURCE_DIR", "E:/MyWork/Github/dsh")).resolve()
OUT = REPO / "data/i18n/rc4_resource.json"
if not SOURCE.is_dir():
    raise SystemExit(f"DSH_SOURCE_DIR 不是目录：{SOURCE}")
loader = L.Loader(SOURCE)
resource = {}
meta = []
for base in ("packages", "apps"):
    for ext in ("*.ts", "*.tsx"):
        for p in (SOURCE / base).rglob(ext):
            rel = str(p.relative_to(SOURCE)).replace("\\", "/")
            if "/tests/" in rel or "/test/" in rel or ".spec." in rel or ".test." in rel:
                continue
            try:
                txt = p.read_text(encoding="utf-8")
            except (OSError, UnicodeDecodeError):
                continue
            if "locale.register(" not in txt:
                continue
            module = loader.load(Path(rel))
            toks = module.toks
            for i, t in enumerate(toks):
                if not (t.kind == "id" and t.val == "register" and i >= 2 and toks[i - 1].kind == "p" and toks[i - 1].val == "." and toks[i + 1].kind == "p" and toks[i + 1].val == "("):
                    continue
                if not (toks[i - 2].kind == "id" and toks[i - 2].val == "locale"):
                    continue
                end = L.match_bracket(toks, i + 1)
                args = L.split_top(toks[i + 2 : end], ",")
                if len(args) < 2:
                    continue
                ns_value, _ = L.eval_expr(args[0], module.resolve_ident)
                assert isinstance(ns_value, str), (rel, t.line, ns_value)
                obj_toks = args[1]
                if len(args) > 2:
                    # locale.register(ns, obj1, obj2) 的多对象写法先合并为一个对象再求值。
                    parts = [args[1]] + [arg for arg in args[2:] if arg]
                    obj_toks = []
                    for k, arg in enumerate(parts):
                        if k:
                            obj_toks.append(L.Tok("p", ",", 0))
                        obj_toks.extend(arg)
                obj_value, why = L.eval_expr(obj_toks, module.resolve_ident)
                assert isinstance(obj_value, dict), (rel, t.line, ns_value, why, obj_value)
                langs = {}
                for lang, dictionary in obj_value.items():
                    assert lang in L.LANGS and isinstance(dictionary, dict), (rel, ns_value, lang)
                    for key, value in dictionary.items():
                        assert isinstance(value, str), (rel, ns_value, lang, key, value)
                    langs[lang] = dictionary
                assert ns_value not in resource, ("dup ns", ns_value, rel, meta[-1] if meta else None)
                resource[ns_value] = langs
                meta.append({"ns": ns_value, "file": rel, "line": t.line, "langs": {k: len(v) for k, v in langs.items()}})

# Desktop 主壳词典（apps/desktop/src/locale.ts）同样属于 8 语种 UI 资源；
# 原版未给它 registry 命名空间，这里用 desktop 作为分组名，key 原样保留。
assert "desktop" not in resource
desktop = loader.load(Path("apps/desktop/src/locale.ts"))
desktop_langs = {}
for lang in L.LANGS:
    dictionary = desktop.resolve_export(lang)
    assert isinstance(dictionary, dict) and all(isinstance(x, str) for x in dictionary.values()), (lang, dictionary)
    desktop_langs[lang] = dictionary
resource["desktop"] = desktop_langs
meta.append({"ns": "desktop", "file": "apps/desktop/src/locale.ts", "line": 0, "langs": {k: len(v) for k, v in desktop_langs.items()}})

# 校验 8 语种键集一致且译文均为字符串。
for ns, langs in resource.items():
    keysets = {lang: set(values) for lang, values in langs.items()}
    base = keysets["en"]
    for lang, keys in keysets.items():
        assert keys == base, (ns, lang, len(base - keys), len(keys - base), sorted(base - keys)[:5], sorted(keys - base)[:5])

raw = json.dumps(resource, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode("utf-8")
OUT.write_bytes(raw)
print(f"{OUT.relative_to(REPO).as_posix()}: namespaces {len(resource)}, keys {sum(len(v['en']) for v in resource.values())}, bytes {len(raw)}, sha256 {hashlib.sha256(raw).hexdigest()}")
for lang in L.LANGS:
    payload = json.dumps({ns: v[lang] for ns, v in resource.items()}, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode("utf-8")
    print(lang, "entries", sum(len(v[lang]) for v in resource.values()), "json_bytes", len(payload))
