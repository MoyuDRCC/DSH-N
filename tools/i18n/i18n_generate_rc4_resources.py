"""从 data/i18n/rc4_resource.json 生成 src/ui/theme/i18n_rc4_resources.inc。

用法（任意工作目录均可）：
    python tools/i18n/i18n_generate_rc4_resources.py

输入为 rc.4 八语种 locale 资源（由 i18n_dump_registrations.py 从源码抽出）。
每个语种输出一段紧凑 JSON，按 UTF-8 字节数切成单行 raw 字符串常量。
"""
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "data/i18n/rc4_resource.json"
OUT = ROOT / "src/ui/theme/i18n_rc4_resources.inc"
LANGS = ["zh", "en", "ja", "es", "fr", "de", "ru", "pt"]
CHUNK_BYTES = 6000
DELIM = "DSH_RC4_I18N"

res = json.loads(SRC.read_text(encoding="utf-8"))
namespaces = sorted(res)
key_counts = {lang: sum(len(res[ns][lang]) for ns in namespaces) for lang in LANGS}
assert len(set(key_counts.values())) == 1, "各语种 key 总数不一致"
for ns in namespaces:
    en_keys = set(res[ns]["en"])
    for lang in LANGS:
        assert set(res[ns][lang]) == en_keys, (ns, lang)
        for value in res[ns][lang].values():
            assert isinstance(value, str), (ns, lang)


def split_chunks(text: str, limit: int):
    """按 UTF-8 字节数切块，不拆字符。"""
    chunks = []
    cur = []
    cur_bytes = 0
    for ch in text:
        size = len(ch.encode("utf-8"))
        if cur and cur_bytes + size > limit:
            chunks.append("".join(cur))
            cur = []
            cur_bytes = 0
        cur.append(ch)
        cur_bytes += size
    if cur:
        chunks.append("".join(cur))
    return chunks


out = [
    "// 由 tools/i18n/i18n_generate_rc4_resources.py 从 data/i18n/rc4_resource.json 生成（dsh-v0.3.0-rc.4 的 locale.register 与 Desktop 主壳 locale 词典），请勿手改。",
    "// 源版本：dsh-v0.3.0-rc.4（22a53e17f6b4c38096bfa655da76c46f2f9887b3），共 95 个命名空间（94 个 locale.register 命名空间 + 1 个 desktop 主壳词典）× 5821 个 key × 8 个内置语种。",
    "// 每个语种为一段紧凑 JSON（namespace → key → 译文），按单行 raw 字符串分块存放，避免单个字面量过长。",
    "",
]
stats = {}
for lang in LANGS:
    payload = json.dumps({ns: res[ns][lang] for ns in namespaces}, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
    assert "\n" not in payload and "\r" not in payload
    assert ")" + DELIM + '"' not in payload
    chunks = split_chunks(payload, CHUNK_BYTES)
    arr = "kRc4I18nChunks" + lang[0].upper() + lang[1:]
    out.append(f"const char* const {arr}[] = {{")
    for chunk in chunks:
        out.append(f'    R"{DELIM}({chunk}){DELIM}",')
    out.append("};")
    out.append("")
    stats[lang] = (key_counts[lang], len(payload.encode("utf-8")), len(chunks))
out.append("const Rc4I18nBlob kRc4I18nBlobs[] = {")
for lang in LANGS:
    arr = "kRc4I18nChunks" + lang[0].upper() + lang[1:]
    out.append(f'    {{"{lang}", {arr}, sizeof({arr}) / sizeof({arr}[0])}},')
out.append("};")

data = ("\n".join(out) + "\n").encode("utf-8")
OUT.write_bytes(data)
print(f"{OUT.relative_to(ROOT).as_posix()}: {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")
for lang in LANGS:
    entries, payload_bytes, chunks = stats[lang]
    print(f"  {lang}: entries={entries} json_bytes={payload_bytes} chunks={chunks}")
