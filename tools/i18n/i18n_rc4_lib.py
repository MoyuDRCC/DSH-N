"""rc.4 TypeScript locale dictionary extractor (helper for i18n_dump_registrations.py)."""
import json, re, sys
from pathlib import Path

LANGS = ['zh', 'en', 'ja', 'es', 'fr', 'de', 'ru', 'pt']

class Tok:
    __slots__ = ('kind', 'val', 'line')
    def __init__(self, kind, val, line):
        self.kind = kind; self.val = val; self.line = line
    def __repr__(self):
        return f'Tok({self.kind},{self.val!r},{self.line})'

class Unsup:
    __slots__ = ('why',)
    def __init__(self, why): self.why = why
    def __repr__(self): return f'<unsupported:{self.why}>'

def is_unsup(v): return isinstance(v, Unsup)

def tokenize(src):
    toks = []; i = 0; n = len(src); line = 1
    while i < n:
        c = src[i]
        if c == '\n': line += 1; i += 1; continue
        if c in ' \t\r\ufeff': i += 1; continue
        if src.startswith('//', i):
            j = src.find('\n', i); i = n if j < 0 else j; continue
        if src.startswith('/*', i):
            j = src.find('*/', i + 2)
            if j < 0: break
            line += src.count('\n', i, j); i = j + 2; continue
        if c in ('"', "'", '\x60'):
            q = c; j = i + 1; buf = []; is_tpl = (q == '\x60'); dynamic = False
            while j < n:
                d = src[j]
                if d == '\\':
                    if j + 1 >= n: break
                    e = src[j + 1]
                    mp = {'n': '\n', 't': '\t', 'r': '\r', 'b': '\b', 'f': '\f', 'v': '\v', '0': '\0', '\\': '\\', "'": "'", '"': '"', chr(96): chr(96), '$': '$'}
                    if e == 'u':
                        if j + 2 < n and src[j + 2] == '{':
                            k = src.find('}', j + 3); code = int(src[j + 3:k], 16); buf.append(chr(code)); j = k + 1; continue
                        buf.append(chr(int(src[j + 2:j + 6], 16))); j += 6; continue
                    if e == 'x':
                        buf.append(chr(int(src[j + 2:j + 4], 16))); j += 4; continue
                    if e == '\n': line += 1; j += 2; continue
                    if e == '\r':
                        j += 2
                        if j < n and src[j] == '\n': j += 1
                        line += 1; continue
                    buf.append(mp.get(e, e)); j += 2; continue
                if is_tpl and d == '$' and j + 1 < n and src[j + 1] == '{':
                    dynamic = True
                    # 跳过模板插值（按括号配对和字符串词法）
                    depth = 1; j += 2
                    while j < n and depth > 0:
                        dd = src[j]
                        if dd in ('"', "'", '\x60'):
                            qq = dd; j += 1
                            while j < n and src[j] != qq:
                                if src[j] == '\\': j += 1
                                j += 1
                            j += 1; continue
                        if dd == '{': depth += 1
                        elif dd == '}': depth -= 1
                        elif dd == '\n': line += 1
                        j += 1
                    buf.append('${...}')
                    continue
                if d == q:
                    j += 1; break
                if d == '\n': line += 1
                if not is_tpl and d == '\n': break
                buf.append(d); j += 1
            val = ''.join(buf)
            if is_tpl and dynamic:
                toks.append(Tok('dyntpl', val, line))
            else:
                toks.append(Tok('str', val, line))
            i = j; continue
        m = re.match(r'[A-Za-z_$][\w$]*', src[i:])
        if m:
            toks.append(Tok('id', m.group(0), line)); i += len(m.group(0)); continue
        m = re.match(r'\d[\w.]*', src[i:])
        if m:
            toks.append(Tok('num', m.group(0), line)); i += len(m.group(0)); continue
        for op in ('...', '===', '!==', '??=', '??', '?.', '&&', '||', '=>', '==', '!=', '<=', '>='):
            if src.startswith(op, i):
                toks.append(Tok('p', op, line)); i += len(op); break
        else:
            toks.append(Tok('p', c, line)); i += 1
    return toks

def match_bracket(toks, i):
    open_v = toks[i].val
    close_v = {'(': ')', '[': ']', '{': '}'}[open_v]
    depth = 0; j = i
    while j < len(toks):
        v = toks[j].val if toks[j].kind == 'p' else None
        if v == open_v: depth += 1
        elif v == close_v:
            depth -= 1
            if depth == 0: return j
        j += 1
    return -1

def snap(toks):
    out = []; depth = 0
    for idx, t in enumerate(toks):
        v = t.val if t.kind == 'p' else None
        if v in (')', ']', '}'):
            depth -= 1
            if depth < 0: depth = 0
            out.append((idx, depth)); continue
        out.append((idx, depth))
        if v in ('(', '[', '{'): depth += 1
    return out

def split_top(toks, sep=','):
    parts = []; cur = []; depth = 0
    for t in toks:
        v = t.val if t.kind == 'p' else None
        if v in ('(', '[', '{'): depth += 1
        elif v in (')', ']', '}'): depth -= 1
        if v == sep and depth == 0:
            parts.append(cur); cur = []
        else:
            cur.append(t)
    parts.append(cur)
    return parts

UNSUP = Unsup('unsupported')

def expr_end(toks, start):
    """返回从 start 开始的初始化表达式在 token 序列中的结束下标（不含）。"""
    if start >= len(toks): return start
    t = toks[start]
    if t.kind == 'p' and t.val in ('(', '[', '{'):
        e = match_bracket(toks, start)
        if e >= 0: return e + 1
    d = 0; end = start
    while end < len(toks):
        tt = toks[end]; vv = tt.val if tt.kind == 'p' else None
        if vv in ('(', '[', '{'): d += 1
        elif vv in (')', ']', '}'):
            if d == 0: break
            d -= 1
        elif d == 0 and vv == ';': break
        elif d == 0 and end > start and tt.kind == 'id' and tt.val in ('const', 'let', 'var', 'export', 'function', 'class', 'interface', 'type', 'import', 'declare', 'return') and toks[end - 1].line < tt.line and toks[end - 1].val not in ('.', '?.', '??', '||', '&&', '+'):
            break
        end += 1
    return end

def parse_array(toks, start=0):
    end = match_bracket(toks, start)
    if end < 0: return Unsup('array-bracket'), -1
    inner = toks[start + 1:end]
    items = []
    for part in split_top(inner, ','):
        if not part: continue
        if part[0].kind == 'p' and part[0].val == '...':
            v, why = eval_expr(part[1:], None)
            if is_unsup(v) or not isinstance(v, list): return Unsup('array-spread'), -1
            items.extend(v)
        else:
            v, why = eval_expr(part, None)
            if is_unsup(v): return v, -1
            items.append(v)
    return items, end + 1

def parse_object(toks, env=None):
    end0 = match_bracket(toks, 0)
    if end0 < 0: return None, None, -1
    body = toks[1:end0]
    entries = []
    i = 0; n = len(body)
    while i < n:
        t = body[i]
        if t.kind == 'p' and t.val == ',':
            i += 1; continue
        if t.kind == 'p' and t.val == '...':
            j = i + 1; depth = 0; sl = []
            while j < n:
                v = body[j].val if body[j].kind == 'p' else None
                if v in ('(', '[', '{'): depth += 1
                elif v in (')', ']', '}'): depth -= 1
                if v == ',' and depth == 0: break
                sl.append(body[j]); j += 1
            entries.append(('spread', sl)); i = j
            continue
        if t.kind == 'id' and t.val in ('get', 'set', 'async') and i + 1 < n and body[i + 1].val not in (':', ',', '}'):
            key = body[i + 1].val
            j = i + 2
            while j < n and not (body[j].kind == 'p' and body[j].val == ':'): j += 1
            if j >= n: entries.append(('computed', key)); break
            j += 1; depth = 0
            while j < n:
                v = body[j].val if body[j].kind == 'p' else None
                if v in ('(', '[', '{'): depth += 1
                elif v in (')', ']', '}'): depth -= 1
                if v == ',' and depth == 0: break
                j += 1
            entries.append(('computed', key)); i = j; continue
        if t.kind == 'p' and t.val == '[':
            e = match_bracket(body, i)
            i = e + 1
            if i < n and body[i].val == ':':
                i += 1; depth = 0
                while i < n:
                    v = body[i].val if body[i].kind == 'p' else None
                    if v in ('(', '[', '{'): depth += 1
                    elif v in (')', ']', '}'): depth -= 1
                    if v == ',' and depth == 0: break
                    i += 1
            entries.append(('computed', '<computed>')); continue
        if t.kind in ('id', 'str', 'num'):
            key = t.val; i += 1
            if i < n and body[i].kind == 'p' and body[i].val == ':':
                i += 1; depth = 0; sl = []
                while i < n:
                    v = body[i].val if body[i].kind == 'p' else None
                    if v in ('(', '[', '{'): depth += 1
                    elif v in (')', ']', '}'): depth -= 1
                    if v == ',' and depth == 0: break
                    sl.append(body[i]); i += 1
                entries.append(('prop', key, sl)); continue
            if i < n and body[i].kind == 'p' and body[i].val in ('(', '<'):
                if body[i].val == '(':
                    e = match_bracket(body, i)
                    i = e + 1
                    if i < n and body[i].val == ':':
                        while i < n and not (body[i].kind == 'p' and body[i].val in ('{', ';')): i += 1
                    if i < n and body[i].val == '{':
                        e2 = match_bracket(body, i); i = e2 + 1
                entries.append(('computed', key)); continue
            entries.append(('prop', key, [Tok('id', key, t.line)]))
            continue
        j = i; depth = 0
        while j < n:
            v = body[j].val if body[j].kind == 'p' else None
            if v in ('(', '[', '{'): depth += 1
            elif v in (')', ']', '}'): depth -= 1
            if v == ',' and depth == 0: break
            j += 1
        entries.append(('computed', '<unknown>')); i = max(j, i + 1)
    return None, entries, end0 + 1

class MethodRef:
    __slots__ = ('obj', 'name')
    def __init__(self, obj, name): self.obj = obj; self.name = name

class GlobalRef:
    __slots__ = ('name',)
    def __init__(self, name): self.name = name

class NamespaceRef:
    __slots__ = ('target',)
    def __init__(self, target): self.target = target

def apply_call(target, args):
    if isinstance(target, MethodRef):
        obj, name = target.obj, target.name
        if name == 'join' and isinstance(obj, list):
            sep = args[0] if args else ','
            if not isinstance(sep, str): return Unsup('join-sep')
            if any(not isinstance(x, str) for x in obj): return Unsup('join-item')
            return sep.join(obj)
        if name == 'trim' and isinstance(obj, str): return obj.strip()
        if name == 'trimStart' and isinstance(obj, str): return obj.lstrip()
        if name == 'trimEnd' and isinstance(obj, str): return obj.rstrip()
        if name == 'toUpperCase' and isinstance(obj, str): return obj.upper()
        if name == 'toLowerCase' and isinstance(obj, str): return obj.lower()
        if name in ('replace', 'replaceAll') and isinstance(obj, str) and len(args) == 2 and all(isinstance(a, str) for a in args):
            return obj.replace(args[0], args[1], 1 if name == 'replace' else -1)
        if name == 'freeze' and isinstance(obj, GlobalRef) and obj.name == 'Object':
            return args[0] if args else UNSUP
        if name == 'assign' and isinstance(obj, GlobalRef) and obj.name == 'Object':
            if args and isinstance(args[0], dict):
                out = {}
                for a in args:
                    if isinstance(a, dict): out.update(a)
                    else: return Unsup('assign')
                return out
        return Unsup(f'method:{name}')
    return Unsup('call')

def eval_expr(toks, env):
    if not toks: return UNSUP, 'empty'
    for idx, d in snap(toks):
        if d == 0 and toks[idx].kind == 'id' and toks[idx].val in ('as', 'satisfies'):
            toks = toks[:idx]
            if not toks: return UNSUP, 'assertion-only'
            break
    for idx, d in snap(toks):
        if d == 0 and toks[idx].kind == 'p' and toks[idx].val == '=>':
            return Unsup('function'), 'function'
    for op in ('??', '||', '&&', '+'):
        depth = 0
        for idx, t in enumerate(toks):
            v = t.val if t.kind == 'p' else None
            if v in ('(', '[', '{'): depth += 1; continue
            if v in (')', ']', '}'): depth -= 1; continue
            if depth == 0 and t.kind == 'p' and t.val == op and idx > 0:
                lv, lr = eval_expr(toks[:idx], env)
                rv, rr = eval_expr(toks[idx + 1:], env)
                if is_unsup(lv): return lv, lr
                if is_unsup(rv): return rv, rr
                if op == '??': return (rv, rr) if lv is None else (lv, lr)
                if op == '||': return (lv, lr) if lv else (rv, rr)
                if op == '&&': return (rv, rr) if lv else (lv, lr)
                if isinstance(lv, str) and isinstance(rv, str): return lv + rv, None
                if isinstance(lv, (int, float)) and isinstance(rv, (int, float)): return lv + rv, None
                return Unsup('plus-types'), 'plus-types'
    depth = 0; q = -1; c = -1
    for idx, t in enumerate(toks):
        v = t.val if t.kind == 'p' else None
        if v in ('(', '[', '{'): depth += 1
        elif v in (')', ']', '}'): depth -= 1
        elif depth == 0 and v == '?': q = idx
        elif depth == 0 and v == ':' and q >= 0: c = idx; break
    if q >= 0 and c > q:
        cv, cr = eval_expr(toks[:q], env)
        if is_unsup(cv): return cv, cr
        return eval_expr(toks[c + 1:] if cv else toks[q + 1:c], env)
    if toks[0].kind == 'p' and toks[0].val == '!':
        v, r = eval_expr(toks[1:], env)
        if is_unsup(v): return v, r
        return (not v), None
    return eval_chain(toks, env)

def eval_chain(toks, env):
    n = len(toks); t0 = toks[0]; i = 0; val = None
    if t0.kind == 'str':
        val = t0.val; i = 1
    elif t0.kind == 'dyntpl':
        return Unsup('template'), 'template'
    elif t0.kind == 'num':
        try: val = int(t0.val) if re.fullmatch(r'\d+', t0.val) else float(t0.val)
        except Exception: val = Unsup('num')
        i = 1
    elif t0.kind == 'p' and t0.val == '(':
        e = match_bracket(toks, 0)
        if e < 0: return Unsup('paren'), 'paren'
        val, why = eval_expr(toks[1:e], env)
        if is_unsup(val): return val, why
        i = e + 1
    elif t0.kind == 'p' and t0.val == '[':
        val, why = parse_array(toks, 0)
        if is_unsup(val): return val, why
        e = match_bracket(toks, 0); i = e + 1
    elif t0.kind == 'p' and t0.val == '{':
        _, entries, end = parse_object(toks, env)
        val, issues = build_dict(entries, env)
        i = end
    elif t0.kind == 'id':
        if t0.val == 'true': val = True; i = 1
        elif t0.val == 'false': val = False; i = 1
        elif t0.val in ('null', 'undefined'): val = None; i = 1
        elif t0.val == 'Object' and n > 1 and toks[1].val == '.': val = GlobalRef('Object'); i = 1
        else:
            if env is None: return Unsup('no-env:' + t0.val), 'no-env'
            val = env(t0.val)
            if is_unsup(val): return val, getattr(val, 'why', 'ident')
            i = 1
    else:
        return Unsup('primary:' + t0.val), 'primary'
    while i < n:
        t = toks[i]
        if t.kind == 'p' and t.val in ('.', '?.'):
            if i + 1 >= n or toks[i + 1].kind != 'id':
                return Unsup('member-syntax'), 'member-syntax'
            name = toks[i + 1].val; i += 2
            if isinstance(val, Unsup): return val, val.why
            if isinstance(val, NamespaceRef):
                val = val.target.resolve_export(name)
                if is_unsup(val): return val, val.why
            elif isinstance(val, dict):
                if name in val: val = val[name]
                else: return Unsup('missing-member:' + name), 'missing-member:' + name
                if is_unsup(val): return val, val.why
            elif isinstance(val, list) and name in ('join', 'length'):
                val = len(val) if name == 'length' else MethodRef(val, name)
            elif isinstance(val, str) and name in ('trim', 'trimStart', 'trimEnd', 'toUpperCase', 'toLowerCase', 'replace', 'replaceAll', 'length'):
                val = len(val) if name == 'length' else MethodRef(val, name)
            elif isinstance(val, GlobalRef):
                val = MethodRef(val, name)
            else:
                return Unsup('member-on:' + type(val).__name__), 'member-on'
        elif t.kind == 'p' and t.val == '[':
            e = match_bracket(toks, i)
            if e < 0: return Unsup('index'), 'index'
            idx, why = eval_expr(toks[i + 1:e], env)
            if is_unsup(idx): return idx, why
            i = e + 1
            if isinstance(val, dict) and isinstance(idx, str) and idx in val: val = val[idx]
            elif isinstance(val, list) and isinstance(idx, int) and 0 <= idx < len(val): val = val[idx]
            else: return Unsup('index-on'), 'index-on'
        elif t.kind == 'p' and t.val == '(':
            e = match_bracket(toks, i)
            if e < 0: return Unsup('call-syntax'), 'call-syntax'
            args = []
            for part in split_top(toks[i + 1:e], ','):
                if not part: continue
                a, why = eval_expr(part, env)
                if is_unsup(a): return a, why
                args.append(a)
            i = e + 1
            val = apply_call(val, args)
            if is_unsup(val): return val, val.why
        elif t.kind == 'p' and t.val in ('as', 'satisfies'):
            break
        else:
            return Unsup('postfix:' + str(t.val)), 'postfix'
    return val, None

def build_dict(entries, env):
    out = {}; issues = []
    for ent in entries:
        kind = ent[0]
        if kind == 'spread':
            v, why = eval_expr(ent[1], env)
            if isinstance(v, dict):
                for k, vv in v.items(): out[k] = vv
            else:
                issues.append(('spread', ' '.join(str(x.val) for x in ent[1])[:80], why or (v.why if is_unsup(v) else 'not-dict')))
        elif kind == 'prop':
            _, key, vtoks = ent
            v, why = eval_expr(vtoks, env)
            out[key] = v
            if is_unsup(v): issues.append(('value', key, v.why))
        else:
            issues.append((kind, ent[1] if len(ent) > 1 else '', 'unsupported'))
    return out, issues

class Module:
    def __init__(self, loader, path):
        self.loader = loader; self.path = path
        self.text = path.read_text(encoding='utf-8')
        self.toks = tokenize(self.text)
        self.decls = {}
        self.imports = {}
        self.exports = {}
        self.export_stars = []
        self._cache = {}
        self._index_top_level()

    def _index_top_level(self):
        toks = self.toks; n = len(toks); depth = 0; i = 0
        while i < n:
            t = toks[i]; v = t.val if t.kind == 'p' else None
            if v in (')', ']', '}'):
                depth = max(0, depth - 1); i += 1; continue
            if depth == 0:
                if t.kind == 'id' and t.val in ('const', 'let', 'var') and not (i > 0 and toks[i - 1].kind == 'id' and toks[i - 1].val == 'as'):
                    if i + 1 < n and toks[i + 1].kind == 'id':
                        name = toks[i + 1].val; j = i + 2; d = 0; ok = False
                        while j < n:
                            vv = toks[j].val if toks[j].kind == 'p' else None
                            if vv in ('(', '[', '{'): d += 1
                            elif vv in (')', ']', '}'):
                                if d == 0: break
                                d -= 1
                            elif d == 0 and vv == ';': break
                            elif d == 0 and vv == '=': ok = True; break
                            j += 1
                        if ok:
                            self.decls[name] = j + 1
                            i = j + 1; continue
                elif t.kind == 'id' and t.val == 'import':
                    j = i + 1; d = 0; end = j
                    while end < n:
                        vv = toks[end].val if toks[end].kind == 'p' else None
                        if vv == '{': d += 1
                        elif vv == '}': d -= 1
                        if d == 0 and end > j and toks[end].kind == 'str': break
                        if vv == ';' and d == 0: break
                        end += 1
                    self._parse_import(i, min(end + 1, n))
                    i = end + 1; continue
                elif t.kind == 'id' and t.val == 'export':
                    self._parse_export(i)
            if v in ('(', '[', '{'):
                depth += 1
            i += 1

    def _parse_import(self, i, end):
        toks = self.toks[i:end]
        if len(toks) < 3: return
        if toks[1].kind == 'id' and toks[1].val == 'type': return
        spec = None; from_idx = -1
        for k, t in enumerate(toks):
            if t.kind == 'id' and t.val == 'from': from_idx = k; break
        if from_idx >= 0 and from_idx + 1 < len(toks) and toks[from_idx + 1].kind == 'str':
            spec = toks[from_idx + 1].val
        elif len(toks) >= 2 and toks[1].kind == 'str':
            return
        else:
            return
        head = toks[1:from_idx if from_idx >= 0 else len(toks)]
        if head and head[0].kind == 'id':
            name = head[0].val
            if name == 'type': return
            self.imports[name] = (spec, 'default')
            if len(head) > 1 and head[1].val == ',': head = head[2:]
            else: head = []
        if head and head[0].val == '{':
            try: e = next(idx for idx, t in enumerate(head) if t.val == '}')
            except StopIteration: e = len(head)
            inner = head[1:e]
            for part in split_top(inner, ','):
                if len(part) >= 3 and part[1].kind == 'id' and part[1].val == 'as':
                    self.imports[part[2].val] = (spec, part[0].val)
                elif len(part) == 1 and part[0].kind == 'id':
                    self.imports[part[0].val] = (spec, part[0].val)
        if any(t.kind == 'p' and t.val == '*' for t in head):
            for k, t in enumerate(head):
                if t.kind == 'id' and t.val == 'as' and k + 1 < len(head):
                    self.imports[head[k + 1].val] = (spec, '*')

    def _parse_export(self, i):
        toks = self.toks; n = len(toks)
        if i + 1 >= n: return
        nxt = toks[i + 1]
        if nxt.kind == 'id' and nxt.val in ('const', 'let', 'var') and i + 2 < n and toks[i + 2].kind == 'id':
            self.exports[toks[i + 2].val] = ('local', toks[i + 2].val); return
        if nxt.kind == 'id' and nxt.val == 'default':
            self.exports['default'] = ('local', 'default'); return
        if nxt.kind == 'p' and nxt.val == '{':
            e = match_bracket(toks, i + 1)
            inner = toks[i + 2:e]
            spec = None
            if e + 2 < n and toks[e + 1].kind == 'id' and toks[e + 1].val == 'from' and toks[e + 2].kind == 'str':
                spec = toks[e + 2].val
            for part in split_top(inner, ','):
                if not part: continue
                if len(part) >= 3 and part[1].val == 'as': local = part[0].val; exported = part[2].val
                elif len(part) == 1: local = exported = part[0].val
                else: continue
                if spec: self.exports[exported] = ('from', spec, local)
                else: self.exports[exported] = ('local', local)
            return
        if nxt.kind == 'p' and nxt.val == '*':
            if i + 3 < n and toks[i + 3].kind == 'str': self.export_stars.append(toks[i + 3].val)
            return

    def lookup_local(self, name):
        if name in self._cache: return self._cache[name]
        if name in self.decls:
            idx = self.decls[name]; toks = self.toks
            end = expr_end(toks, idx)
            slice_t = toks[idx:end]
            self._cache[name] = Unsup('evaluating')
            val, why = eval_expr(slice_t, self.resolve_ident)
            if is_unsup(val): val = Unsup(name + ':' + val.why)
            self._cache[name] = val
            return val
        # 函数体/块内的局部 const（accessDictionaries、managerDictionaries、locale、namespace 等）
        toks0 = self.toks
        for k in range(len(toks0) - 2):
            if toks0[k].kind == 'id' and toks0[k].val in ('const', 'let', 'var') and toks0[k + 1].kind == 'id' and toks0[k + 1].val == name:
                if k > 0 and toks0[k - 1].kind == 'id' and toks0[k - 1].val == 'as': continue
                j = k + 2; d = 0; ok = False
                while j < len(toks0):
                    vv = toks0[j].val if toks0[j].kind == 'p' else None
                    if vv in ('(', '[', '{'): d += 1
                    elif vv in (')', ']', '}'):
                        if d == 0: break
                        d -= 1
                    elif d == 0 and vv == ';': break
                    elif d == 0 and vv == '=': ok = True; break
                    j += 1
                if not ok: continue
                end = expr_end(toks0, j + 1)
                self._cache[name] = Unsup('evaluating')
                val, why = eval_expr(toks0[j + 1:end], self.resolve_ident)
                if is_unsup(val): val = Unsup(name + ':' + val.why)
                self._cache[name] = val
                return val
        if name in self.imports:
            spec, imported = self.imports[name]
            target = self.loader.resolve_module(self.path, spec)
            if target is None: return Unsup('import-unresolved:' + spec)
            if imported == '*':
                val = NamespaceRef(target); self._cache[name] = val; return val
            val = target.resolve_export(imported)
            self._cache[name] = val; return val
        return Unsup('unknown-ident:' + name)

    def resolve_ident(self, name):
        return self.lookup_local(name)

    def resolve_export(self, name):
        if name in self.exports:
            kind = self.exports[name]
            if kind[0] == 'local':
                if kind[1] == 'default': return Unsup('default')
                return self.lookup_local(kind[1])
            if kind[0] == 'from':
                target = self.loader.resolve_module(self.path, kind[1])
                if target is None: return Unsup('reexport-unresolved:' + kind[1])
                return target.resolve_export(kind[2])
        if name in self.decls:
            return self.lookup_local(name)
        for spec in self.export_stars:
            target = self.loader.resolve_module(self.path, spec)
            if target is None: continue
            v = target.resolve_export(name)
            if not is_unsup(v): return v
        return Unsup('missing-export:' + name)

class Loader:
    def __init__(self, root):
        self.root = Path(root)
        self.modules = {}
        self.pkgs = {}
        for base in ('packages', 'apps'):
            bp = self.root / base
            if not bp.exists(): continue
            for pj in bp.rglob('package.json'):
                if 'node_modules' in pj.parts or 'tests' in pj.parts: continue
                try: info = json.loads(pj.read_text(encoding='utf-8'))
                except Exception: continue
                if info.get('name'): self.pkgs[info['name']] = pj.parent
    def resolve_module(self, from_path, spec):
        if spec.startswith('.'):
            base = (from_path.parent / spec).resolve()
            cands = []
            if base.suffix == '.js': cands += [base.with_suffix('.ts'), base.with_suffix('.tsx')]
            cands += [base, Path(str(base) + '.ts'), Path(str(base) + '.tsx'), base / 'index.ts', base / 'index.tsx']
            for c in cands:
                if c.is_file():
                    try: rel = c.resolve().relative_to(self.root.resolve())
                    except Exception: return None
                    return self.load(rel)
            return None
        parts = spec.split('/')
        pkgname = None; sub = []
        for k in range(len(parts), 0, -1):
            cand = '/'.join(parts[:k])
            if cand in self.pkgs: pkgname = cand; sub = parts[k:]; break
        if pkgname is None: return None
        pkgdir = self.pkgs[pkgname]
        try: relpkg = self.root.resolve() / pkgdir.resolve().relative_to(self.root.resolve())
        except Exception: return None
        if not sub:
            cands = [relpkg / 'src' / 'index.ts', relpkg / 'src' / 'client' / 'index.ts', relpkg / 'src' / 'index.tsx', relpkg / 'src' / 'client' / 'index.tsx']
        else:
            sp = '/'.join(sub)
            if sp.endswith('.js'): sp = sp[:-3] + '.ts'
            cands = [relpkg / 'src' / sp, relpkg / 'src' / (sp + '.ts'), relpkg / 'src' / (sp + '.tsx'), relpkg / 'src' / 'client' / (sp + '.ts'), relpkg / 'src' / 'client' / (sp + '.tsx'), relpkg / 'src' / 'client' / sp / 'index.ts', relpkg / 'src' / sp / 'index.ts']
        for c in cands:
            if c.is_file():
                try: rel = c.resolve().relative_to(self.root.resolve())
                except Exception: continue
                return self.load(rel)
        return None
    def load(self, rel):
        key = str(rel).replace('\\', '/')
        if key in self.modules: return self.modules[key]
        m = Module(self, self.root / key)
        self.modules[key] = m
        return m
    def resolve_export(self, module, name):
        return module.resolve_export(name)
