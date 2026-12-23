"""从 data/i18n 的 685 条译文源生成 src/ui/theme/i18n_dshn_translations.inc。

用法（任意工作目录均可）：
    python tools/i18n/i18n_generate_translations.py

输入：
    data/i18n/ui_i18n_r2_remaining.txt  每行 count\tzh\ten\tlocation，行序即源文对索引 0..684
    data/i18n/translations/<lang>.json  键 "0".."684" 对应上述行序的译文
输出先按 ja/es/fr/de/ru/pt 分语种，再按源文对行序排列。源文与译文里残留的换行转义
（一个或两个反斜杠后跟 n）还原为真换行，再写成 C++ 字符串字面量。
"""
import hashlib
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PAIRS = ROOT / "data/i18n/ui_i18n_r2_remaining.txt"
TRANS_DIR = ROOT / "data/i18n/translations"
OUT = ROOT / "src/ui/theme/i18n_dshn_translations.inc"
LANGS = ("ja", "es", "fr", "de", "ru", "pt")
ESCAPED_NEWLINE = re.compile(r"\\+n")


def real_newlines(text: str) -> str:
    """把源数据里残留的换行转义还原为真换行。"""
    return ESCAPED_NEWLINE.sub("\n", text)


def cpp_string(value: str) -> str:
    """按 JSON 字符串转义写出 C++ 字符串字面量。"""
    return json.dumps(value, ensure_ascii=False)


raw = PAIRS.read_bytes().decode("utf-8")
assert raw.endswith("\r\n"), "源文对文件须以 CRLF 结尾"
rows = [line.split("\t") for line in raw[:-2].split("\r\n")]
assert all(len(row) == 4 for row in rows), "源文对每行须为 count、zh、en、location 四列"

indexes = [str(i) for i in range(len(rows))]
translations = {}
for lang in LANGS:
    data = json.loads((TRANS_DIR / f"{lang}.json").read_text(encoding="utf-8"))
    assert list(data) == indexes, f"{lang}.json 的键须按序为 0..{len(rows) - 1}"
    assert all(isinstance(value, str) for value in data.values())
    translations[lang] = data

# 注释里的换行字面量沿用已提交 inc 的写法：两个反斜杠加 n。
nl_doc = chr(92) * 2 + "n"
out = [
    "// DSH-N 自有 tr(zh,en) 源文（rc.4 词典无源文）的六语种译文；由 tools/i18n/i18n_generate_translations.py 从 data/i18n/translations/<lang>.json 生成，请勿手改。",
    f"// 共 {len(rows)} 源文对 × 6 语种。保留 en 的前后空白与末尾标点形状；源文里的 {nl_doc}（C++ 字面量）还原为真换行。",
    "constexpr DshnTranslation kDshnTranslations[] = {",
]
for lang in LANGS:
    for i, (_, zh, en, _location) in enumerate(rows):
        text = translations[lang][str(i)]
        fields = [lang, real_newlines(zh), real_newlines(en), real_newlines(text)]
        out.append("    {" + ", ".join(cpp_string(field) for field in fields) + "},")
out.append("};")

source = ("\n".join(out) + "\n").encode("utf-8")
OUT.write_bytes(source)
print(f"{OUT.relative_to(ROOT).as_posix()}: {len(rows) * len(LANGS)} entries, {len(source)} bytes, sha256 {hashlib.sha256(source).hexdigest()}")
