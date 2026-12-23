"""从 data/i18n/ui_i18n_r2_aliases.json 生成 src/ui/theme/i18n_dshn_aliases.inc。

用法（任意工作目录均可）：
    python tools/i18n/i18n_generate_aliases.py

每条别名把 DSH-N 的 (zh, en) 源文对映射到 data/i18n/rc4_resource.json 中的 rc.4 键。
写出前硬校验六语种目标译文的前后缀符号、空白与占位符集合同源文对一致；任一不符即退出且不写文件。
输出沿用已提交 inc 的 CRLF 行尾。
"""
import hashlib
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import i18n_alias_boundary as B

RESOURCE = ROOT / "data/i18n/rc4_resource.json"
ALIASES = ROOT / "data/i18n/ui_i18n_r2_aliases.json"
OUT = ROOT / "src/ui/theme/i18n_dshn_aliases.inc"
LANGS = B.LANGS
PH = re.compile(r"\{[^{}]+\}")

R = json.loads(RESOURCE.read_text(encoding="utf-8"))
A = json.loads(ALIASES.read_text(encoding="utf-8"))


def lit(value: str) -> str:
    if any(ord(c) < 32 and c not in "\n\t\r" for c in value):
        raise SystemExit("REFUSED: unexpected control character in source literal")
    return json.dumps(value, ensure_ascii=False)


seen = set()
for a in A:
    pair = (a["zh"], a["en"])
    if pair in seen:
        raise SystemExit(f"REFUSED: duplicate source pair idx={a['idx']}")
    seen.add(pair)
    targets = {lang: R[a["ns"]][lang][a["key"]] for lang in LANGS}
    problems = B.boundary_problems(a["zh"], a["en"], targets)
    if problems:
        raise SystemExit(f"REFUSED: boundary mismatch idx={a['idx']} {a['ns']}.{a['key']}: {problems}")
    src_ph = set(PH.findall(a["zh"])) | set(PH.findall(a["en"]))
    for lang in LANGS:
        if set(PH.findall(targets[lang])) != src_ph:
            raise SystemExit(f"REFUSED: placeholder mismatch idx={a['idx']} lang={lang}")

# 再对整表走一遍边界硬校验，任一不一致都不写文件。
B.check_alias_boundaries(A, R)

out = [
    "// DSH-N 既有/改写 tr(zh,en) 源文对 → rc.4 词典键的有限对照表（仅映射到 rc.4 已有原文，不新增可见文案）。",
    "// 由 tools/i18n/i18n_generate_aliases.py 从 data/i18n/ui_i18n_r2_aliases.json 生成，请勿手改。",
    "// 生成时硬校验：六语种译文的前后缀符号/空白与占位符集合须与 DSH-N 源文对一致，否则拒绝写出。",
    f"// 基线 dsh-v0.3.0-rc.4 (22a53e17f6b4c38096bfa655da76c46f2f9887b3)；共 {len(A)} 条。",
    "constexpr DshnI18nAlias kDshnI18nAliases[] = {",
]
for a in A:
    fields = [a["zh"], a["en"], a["ns"], a["key"]]
    out.append("    {" + ", ".join(lit(field) for field in fields) + "},")
out.append("};")
out.append("")

# 显式指定 CRLF 行尾，与已提交 inc 保持字节一致。
written = ("\r\n".join(out)).encode("utf-8")
OUT.write_bytes(written)
print(f"{OUT.relative_to(ROOT).as_posix()}: {len(A)} aliases, {len(written)} bytes, sha256 {hashlib.sha256(written).hexdigest()}")
