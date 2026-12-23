import json

LANGS = ('ja', 'es', 'fr', 'de', 'ru', 'pt')
CANON_PUNCT = {
    '：': ':', '．': '.', '。': '.', '，': ',', '、': ',', '；': ';', '！': '!', '？': '?',
    '（': '(', '）': ')', '「': '"', '」': '"', '“': '"', '”': '"', '…': '...',
    '–': '-', '—': '-', '−': '-', '‒': '-', '﹘': '-',
}
PUNCT = set('.,;:!?()[]{}<>"\'+-/\\*%')


def tail_signature(s):
    t = s.rstrip(' \t\r\n\u00a0\u202f')
    if not t:
        return ''
    c = t[-1]
    return CANON_PUNCT.get(c, c if c in PUNCT else '')


def head_signature(s):
    t = s.lstrip(' \t\r\n\u00a0\u202f')
    if not t:
        return ''
    c = t[0]
    return CANON_PUNCT.get(c, c if c in PUNCT else '')


def trailing_gap(s):
    return len(s) - len(s.rstrip(' \t\r\n\u00a0\u202f'))


def leading_gap(s):
    return len(s) - len(s.lstrip(' \t\r\n\u00a0\u202f'))


def boundary_problems(zh, en, targets):
    """返回目标译文与 DSH-N 源文对 (zh, en) 的边界不一致项；空列表才允许进入 alias 表。"""
    problems = []
    src_tail = {tail_signature(zh), tail_signature(en)}
    src_head = {head_signature(zh), head_signature(en)}
    for lang in LANGS:
        v = targets[lang]
        if tail_signature(v) not in src_tail:
            problems.append(f'{lang}: trailing token {tail_signature(v)!r} not in {sorted(src_tail)}')
        if head_signature(v) not in src_head:
            problems.append(f'{lang}: leading token {head_signature(v)!r} not in {sorted(src_head)}')
        if trailing_gap(v) != trailing_gap(en):
            problems.append(f'{lang}: trailing whitespace {trailing_gap(v)} != en {trailing_gap(en)}')
        if leading_gap(v) != leading_gap(en):
            problems.append(f'{lang}: leading whitespace {leading_gap(v)} != en {leading_gap(en)}')
    return problems


def check_alias_boundaries(aliases, resource):
    """硬校验：任一 alias 的六语种目标尾缀/前缀不一致即抛 SystemExit，不生成文件。"""
    bad = []
    for a in aliases:
        targets = {lang: resource[a['ns']][lang][a['key']] for lang in LANGS}
        problems = boundary_problems(a['zh'], a['en'], targets)
        if problems:
            bad.append((a, problems))
    if bad:
        lines = [f"{a.get('idx', '?')} {a['ns']}.{a['key']} : {'; '.join(p[:5])}" for a, p in bad[:20]]
        raise SystemExit(f'REFUSED: {len(bad)} alias boundary mismatches\n' + '\n'.join(lines))
