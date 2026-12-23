#!/usr/bin/env python3
"""从锁定的 @earendil-works/pi-ai@1.11.0 输入生成 DSH-N provider 目录表与变更清单。"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
from collections import Counter
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent.parent
INPUT_DIR = TOOLS_DIR / 'inputs'
PI_AI_DIR = INPUT_DIR / 'pi-ai-1.11.0'
PROVIDERS_DIR = PI_AI_DIR / 'providers-data'
PROFILES_PATH = INPUT_DIR / 'provider-profiles.json'
BASELINE_PATH = INPUT_DIR / 'dshn-pi-ai-1.9.0-baseline.json'
TABLE_PATH = REPO_ROOT / 'src/llm/provider_catalog_table.cpp'
CHANGES_JSON_PATH = TOOLS_DIR / 'pi-ai-1.11.0-changes.json'
CHANGES_MD_PATH = TOOLS_DIR / 'pi-ai-1.11.0-changes.md'

THINKING_FORMATS_KEPT = {'deepseek', 'zai', 'qwen', 'qwen-chat-template', 'openrouter'}
BASE_EFFORT_LEVELS = [('off', ''), ('minimal', 'minimal'), ('low', 'low'), ('medium', 'medium'), ('high', 'high')]


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def fail(message: str) -> None:
    raise SystemExit('provider catalog: ' + message)


def verify_inputs(manifest: dict) -> None:
    if manifest.get('package') != '@earendil-works/pi-ai' or manifest.get('version') != '1.11.0':
        fail('manifest package/version must be @earendil-works/pi-ai@1.11.0')
    if sha256_file(PI_AI_DIR / 'provider-data.generated.ts') != manifest['provider_data_generated_sha256']:
        fail('provider-data.generated.ts checksum mismatch')
    manifest_file = PROVIDERS_DIR / '.manifest.json'
    if sha256_file(manifest_file) != manifest['providers_manifest_sha256']:
        fail('providers-data/.manifest.json checksum mismatch')
    upstream_manifest = json.loads(manifest_file.read_text(encoding='utf-8'))
    expected_files = upstream_manifest['files']
    actual = {p.name for p in PROVIDERS_DIR.glob('*.json') if p.name != '.manifest.json'}
    if actual != set(expected_files):
        fail('provider data file set differs from locked pi-ai manifest')
    for name, digest in expected_files.items():
        if sha256_file(PROVIDERS_DIR / name) != digest:
            fail('provider data checksum mismatch: ' + name)
    if sha256_file(BASELINE_PATH) != manifest['baseline']['sha256']:
        fail('baseline checksum mismatch')


def parse_provider_data_ts(text: str) -> list[dict]:
    providers: list[dict] = []
    pattern = re.compile(r"^  '([^']+)': \{ (.*) \},$")
    for line in text.splitlines():
        m = pattern.match(line)
        if not m:
            continue
        pid, body = m.groups()

        def string_array(key: str) -> list[str]:
            mm = re.search(key + r": \[([^\]]*)\]", body)
            return re.findall(r"'([^']*)'", mm.group(1)) if mm else []

        default_m = re.search(r"defaultBaseURL: '([^']*)'", body)
        providers.append({
            'id': pid,
            'env': string_array('env'),
            'base_url_env': string_array('baseURLEnv'),
            'default_base_url': default_m.group(1) if default_m else '',
        })
    if len(providers) != 44:
        fail(f'expected 44 providers in provider-data.generated.ts, got {len(providers)}')
    return providers


def reasoning_efforts(model: dict) -> str:
    if not model.get('reasoning'):
        return ''
    levels = {k: v for k, v in BASE_EFFORT_LEVELS}
    order = [k for k, _ in BASE_EFFORT_LEVELS]
    for level, wire in (model.get('thinkingLevelMap') or {}).items():
        if level not in levels:
            order.append(level)
        if wire is None:
            levels.pop(level, None)
        else:
            levels[level] = wire
    return ','.join(f'{k}={levels[k]}' for k in order if k in levels)


def map_model(model: dict) -> dict:
    compat = model.get('compat') or {}
    thinking_format = compat.get('thinkingFormat', '')
    if thinking_format not in THINKING_FORMATS_KEPT:
        thinking_format = ''
    headers_text = '|'.join(f'{k}: {v}' for k, v in (model.get('headers') or {}).items())
    tool_id = ''
    if 'requiresToolCallId' in compat:
        tool_id = '1' if compat['requiresToolCallId'] else '0'
    mapped = {
        'protocol': model['api'],
        'id': model['id'],
        'name': model['name'],
        'context_window': int(model['contextWindow']),
        'max_tokens': int(model['maxTokens']),
        'input': list(model['input']),
        'efforts': reasoning_efforts(model),
        'base_url': model.get('baseUrl') or '',
        'thinking_format': thinking_format,
        'prompt_cache_key_mode': compat.get('promptCacheKeyMode', ''),
        'requires_non_null': '1' if compat.get('requiresNonNullAssistantContent') else '',
        'requires_tools_with_history': '1' if compat.get('requiresToolsWithToolHistory') else '',
        'headers': headers_text,
        # DSH-N 对 supportsLongCacheRetention 的映射：显式 false 才关闭；缺省沿用默认 true。
        'supports_long_cache_retention': '0' if compat.get('supportsLongCacheRetention') is False else '1',
        'thinking_config': compat.get('thinkingConfig', ''),
        'requires_tool_call_id': tool_id,
        # 以下上游元数据不进入目录表，仅用于差异报告，避免把未消费字段的变更静默丢掉。
        'cost': model.get('cost'),
        'input_limits': model.get('inputLimits'),
        'supports_strict_mode': compat.get('supportsStrictMode'),
        'thinking_token_budget_field': compat.get('thinkingTokenBudgetField'),
    }
    for value in mapped.values():
        if isinstance(value, str) and ('\t' in value or '\n' in value or '\r' in value):
            fail(f"model {mapped['id']} contains a tab/newline in a table field")
    return mapped


def build_catalog(manifest: dict) -> list[dict]:
    profiles = json.loads(PROFILES_PATH.read_text(encoding='utf-8'))
    provider_data = parse_provider_data_ts((PI_AI_DIR / 'provider-data.generated.ts').read_text(encoding='utf-8'))
    display_names = profiles['display_names']
    auth_overrides = profiles['auth_overrides']
    cred_overrides = profiles['credential_envs_overrides']
    protocol_fallbacks = profiles['protocol_fallbacks']
    catalog: list[dict] = []
    for meta in provider_data:
        pid = meta['id']
        if pid not in display_names:
            fail('missing display name for ' + pid)
        raw = json.loads((PROVIDERS_DIR / (pid + '.json')).read_text(encoding='utf-8'))
        models: list[dict] = []
        api_count: Counter[str] = Counter()
        for api, groups in raw.items():
            for model in groups.values():
                if model.get('type', 'chat') != 'chat':
                    continue
                api_count[api] += 1
                models.append(map_model(model))
        # provider 路由默认协议取模型最多的 api；没有聊天模型的目录 provider 使用固定的上游回退值。
        protocol = api_count.most_common(1)[0][0] if api_count else protocol_fallbacks.get(pid, '')
        if not protocol:
            fail('cannot determine default protocol for ' + pid)
        catalog.append({
            'id': pid,
            'display_name': display_names[pid],
            'protocol': protocol,
            'default_base_url': meta['default_base_url'],
            'env': meta['env'],
            'base_url_env': meta['base_url_env'],
            'auth': auth_overrides.get(pid, 'by-protocol'),
            'credential_envs': cred_overrides.get(pid, meta['env']),
            'models': models,
        })
    return catalog


def csv(values: list[str]) -> str:
    return ','.join(values)


def render_provider_rows(provider: dict) -> str:
    rows = ['\t'.join([
        provider['id'], provider['display_name'], provider['protocol'], provider['default_base_url'],
        csv(provider['env']), csv(provider['base_url_env']), provider['auth'], csv(provider['credential_envs']),
        str(len(provider['models'])),
    ])]
    for m in provider['models']:
        rows.append('\t'.join([
            m['protocol'], m['id'], m['name'], str(m['context_window']), str(m['max_tokens']), csv(m['input']),
            m['efforts'], m['base_url'], m['thinking_format'], m['prompt_cache_key_mode'], m['requires_non_null'],
            m['requires_tools_with_history'], m['headers'], m['supports_long_cache_retention'],
            m['thinking_config'], m['requires_tool_call_id'],
        ]))
    return '\n'.join(rows) + '\n'


def render_table(catalog: list[dict]) -> str:
    chunks: list[str] = []
    for start in range(0, len(catalog), 12):
        chunks.append(''.join(render_provider_rows(p) for p in catalog[start:start + 12]))
    # 两个 raw string 字面量：每段保持在既有快照已验证的尺寸范围内。
    half = sum(len(c) for c in chunks) // 2
    split = 1
    acc = len(chunks[0])
    while split < len(chunks) and acc < half:
        acc += len(chunks[split])
        split += 1
    if len(chunks) < 2:
        fail('provider catalog unexpectedly small; cannot split table literals')
    part1 = ''.join(chunks[:split])
    part2 = ''.join(chunks[split:])
    for part in (part1, part2):
        if ')DSHCAT' in part:
            fail('table payload contains raw string delimiter')
    return (
        '// 由 tools/pi_ai_catalog/generate_provider_catalog.py 从锁定的 @earendil-works/pi-ai@1.11.0 快照生成。\n'
        '// 数据行格式见 llm/provider_catalog.cpp 的 parseCatalogTable；请勿手工编辑。\n'
        '#include "llm/provider_catalog_internal.h"\n'
        '\n'
        'namespace dsh::llm::detail {\n'
        '\n'
        'extern const char* const kCatalogTablePart1 = R"DSHCAT(\n'
        + part1 +
        ')DSHCAT";\n'
        '\n'
        'extern const char* const kCatalogTablePart2 = R"DSHCAT(\n'
        + part2 +
        ')DSHCAT";\n'
        '\n'
        '}  // namespace dsh::llm::detail\n'
    )

def baseline_models(path: Path) -> list[dict]:
    raw = json.loads(path.read_text(encoding='utf-8'))
    out = []
    for p in raw:
        models = []
        for m in p['models']:
            models.append({
                'protocol': m['protocol'], 'id': m['id'], 'name': m['name'], 'context_window': m['context'],
                'max_tokens': m['max_tokens'], 'input': m['input'], 'efforts': m['efforts'],
                'thinking_format': m['thinking_format'], 'prompt_cache_key_mode': m['prompt_cache_key_mode'],
                'requires_non_null': m['req_non_null'], 'requires_tools_with_history': m['req_tools_history'],
                'headers': m['headers'], 'supports_long_cache_retention': m['supports_long_cache'],
                'thinking_config': m['thinking_config'], 'requires_tool_call_id': m['requires_tool_call_id'],
                'cost': m['cost'], 'input_limits': m['input_limits'],
                'supports_strict_mode': m['supports_strict_mode'],
                'thinking_token_budget_field': m['thinking_token_budget_field'],
            })
        out.append({'id': p['id'], 'models': models})
    return out


COMPARE_FIELDS = (
    ('protocol', 'protocol'),
    ('name', 'name'),
    ('context_window', 'contextWindow'),
    ('max_tokens', 'maxTokens'),
    ('input', 'input'),
    ('efforts', 'reasoningEfforts'),
    ('thinking_format', 'thinkingFormat'),
    ('prompt_cache_key_mode', 'promptCacheKeyMode'),
    ('requires_non_null', 'requiresNonNullAssistantContent'),
    ('requires_tools_with_history', 'requiresToolsWithToolHistory'),
    ('headers', 'headers'),
    ('supports_long_cache_retention', 'supportsLongCacheRetention'),
    ('thinking_config', 'thinkingConfig'),
    ('requires_tool_call_id', 'requiresToolCallId'),
    ('cost', 'cost'),
    ('input_limits', 'inputLimits'),
    ('supports_strict_mode', 'supportsStrictMode'),
    ('thinking_token_budget_field', 'thinkingTokenBudgetField'),
)


def compute_changes(catalog: list[dict], baseline: list[dict]) -> dict:
    old_providers = {p['id']: p for p in baseline}
    new_provider_ids = [p['id'] for p in catalog]
    old_provider_ids = [p['id'] for p in baseline]
    removed: dict[str, list[str]] = {}
    added: dict[str, list[str]] = {}
    changed: list[dict] = []
    per_provider: list[dict] = []
    for provider in catalog:
        pid = provider['id']
        new_models = provider['models']
        old_models = old_providers.get(pid, {'models': []})['models']
        old_by_id = {m['id']: m for m in old_models}
        new_by_id = {m['id']: m for m in new_models}
        gone = [m['id'] for m in old_models if m['id'] not in new_by_id]
        fresh = [m['id'] for m in new_models if m['id'] not in old_by_id]
        if gone:
            removed[pid] = gone
        if fresh:
            added[pid] = fresh
        per_provider.append({
            'id': pid,
            'models_before': len(old_models),
            'models_after': len(new_models),
            'removed': len(gone),
            'added': len(fresh),
        })
        for model in new_models:
            old_model = old_by_id.get(model['id'])
            if old_model is None:
                continue
            diff = {}
            for field, label in COMPARE_FIELDS:
                before = old_model.get(field)
                after = model.get(field)
                if before != after:
                    diff[label] = {'from': before, 'to': after}
            if diff:
                changed.append({'provider': pid, 'id': model['id'], 'changes': diff})
    for pid in old_provider_ids:
        if pid not in new_provider_ids:
            removed[pid] = [m['id'] for m in old_providers[pid]['models']]

    def count_changed(label: str) -> int:
        return sum(1 for c in changed if label in c['changes'])

    google_compat = []
    tc_counts: Counter[str] = Counter()
    tool_id_counts: Counter[str] = Counter()
    for provider in catalog:
        for model in provider['models']:
            tc = model['thinking_config']
            tool_id = model['requires_tool_call_id']
            if not tc and not tool_id:
                continue
            google_compat.append({
                'provider': provider['id'],
                'id': model['id'],
                'thinkingConfig': tc or None,
                'requiresToolCallId': None if tool_id == '' else tool_id == '1',
            })
            if tc:
                tc_counts[tc] += 1
            if tool_id:
                tool_id_counts['true' if tool_id == '1' else 'false'] += 1
    return {
        'schema': 1,
        'from': {
            'label': 'DSH-N 7c33a5a provider catalog snapshot (pi-ai 1.9.0)',
            'providers': len(baseline),
            'models': sum(len(p['models']) for p in baseline),
        },
        'to': {
            'package': '@earendil-works/pi-ai',
            'version': '1.11.0',
            'providers': len(catalog),
            'models': sum(len(p['models']) for p in catalog),
        },
        'summary': {
            'providers_removed': [pid for pid in old_provider_ids if pid not in new_provider_ids],
            'providers_added': [pid for pid in new_provider_ids if pid not in old_provider_ids],
            'models_removed': sum(len(v) for v in removed.values()),
            'models_added': sum(len(v) for v in added.values()),
            'name_changed': count_changed('name'),
            'context_window_changed': count_changed('contextWindow'),
            'max_tokens_changed': count_changed('maxTokens'),
            'reasoning_effort_changed': count_changed('reasoningEfforts'),
            'thinking_format_changed': count_changed('thinkingFormat'),
            'supports_long_cache_retention_changed': count_changed('supportsLongCacheRetention'),
            'headers_changed': count_changed('headers'),
            'requires_non_null_assistant_content_changed': count_changed('requiresNonNullAssistantContent'),
            'requires_tools_with_tool_history_changed': count_changed('requiresToolsWithToolHistory'),
            'protocol_changed': count_changed('protocol'),
            'input_changed': count_changed('input'),
            'prompt_cache_key_mode_changed': count_changed('promptCacheKeyMode'),
            'cost_changed': count_changed('cost'),
            'input_limits_changed': count_changed('inputLimits'),
            'supports_strict_mode_changed': count_changed('supportsStrictMode'),
            'thinking_token_budget_field_changed': count_changed('thinkingTokenBudgetField'),
            'thinking_config_changed': count_changed('thinkingConfig'),
            'requires_tool_call_id_changed': count_changed('requiresToolCallId'),
            'google_thinking_config': dict(tc_counts),
            'google_requires_tool_call_id': dict(tool_id_counts),
        },
        'providers': per_provider,
        'removed': removed,
        'added': added,
        'changed': changed,
        'google_compat': google_compat,
    }


def md_escape(value: object) -> str:
    return str(value).replace('|', '\\|')


def render_changes_md(changes: dict) -> str:
    old = changes['from']
    new = changes['to']
    summary = changes['summary']
    lines = [
        '# pi-ai 1.11.0 目录变更（DSH-N 1.9.0 快照 → 1.11.0）',
        '',
        '数据来源：`tools/pi_ai_catalog/inputs/pi-ai-1.11.0/`（`@earendil-works/pi-ai@1.11.0`，校验与版本见该目录 `manifest.json`）。',
        f"模型总数：{old['models']} → {new['models']}（{new['models'] - old['models']:+d}）；provider 数：{old['providers']} → {new['providers']}。",
        '',
        '机器可读的完整差异见同目录 `pi-ai-1.11.0-changes.json`：`changed` 列出全部发生变化的模型字段（含未进入目录表的 `cost` / `inputLimits` / compat 元数据）；本文件为摘要。',
        '',
        '## Provider 模型数',
        '',
        '| Provider | 1.9.0 | 1.11.0 | 删除 | 新增 |',
        '|---|---:|---:|---:|---:|',
    ]
    for p in changes['providers']:
        lines.append(f"| `{p['id']}` | {p['models_before']} | {p['models_after']} | {p['removed']} | {p['added']} |")
    lines += ['', '## 删除的模型 ID', '']
    if changes['removed']:
        for pid, ids in changes['removed'].items():
            lines.append(f"### `{pid}`（{len(ids)}）")
            lines.append('')
            lines += [f"- `{mid}`" for mid in ids]
            lines.append('')
    else:
        lines += ['无', '']
    lines += ['## 新增的模型 ID', '']
    if changes['added']:
        for pid, ids in changes['added'].items():
            lines.append(f"### `{pid}`（{len(ids)}）")
            lines.append('')
            lines += [f"- `{mid}`" for mid in ids]
            lines.append('')
    else:
        lines += ['无', '']
    lines += ['## 容量变化', '']
    for label, title in (('contextWindow', 'contextWindow'), ('maxTokens', 'maxTokens')):
        rows = [c for c in changes['changed'] if label in c['changes']]
        lines += [f'### {title}', '', f'共 {len(rows)} 个模型。', '']
        if rows:
            lines += ['| Provider | 模型 | 旧 | 新 | 变化 |', '|---|---|---:|---:|---:|']
            for c in rows:
                d = c['changes'][label]
                lines.append(f"| `{c['provider']}` | `{md_escape(c['id'])}` | {d['from']} | {d['to']} | {int(d['to']) - int(d['from']):+d} |")
            lines.append('')
        else:
            lines += ['无', '']
    lines += ['## 推理档位变化', '']
    rows = [c for c in changes['changed'] if 'reasoningEfforts' in c['changes']]
    lines += [f'共 {len(rows)} 个模型；旧/新为 `档位=wire` 列表。', '']
    if rows:
        lines += ['| Provider | 模型 | 旧档位 | 新档位 |', '|---|---|---|---|']
        for c in rows:
            d = c['changes']['reasoningEfforts']
            lines.append(f"| `{c['provider']}` | `{md_escape(c['id'])}` | `{d['from']}` | `{d['to']}` |")
        lines.append('')
    else:
        lines += ['无', '']
    lines += ['## 名称变化', '']
    rows = [c for c in changes['changed'] if 'name' in c['changes']]
    lines += [f'共 {len(rows)} 个模型。', '']
    if rows:
        lines += ['| Provider | 模型 | 旧名称 | 新名称 |', '|---|---|---|---|']
        for c in rows:
            d = c['changes']['name']
            lines.append(f"| `{c['provider']}` | `{md_escape(c['id'])}` | {md_escape(d['from'])} | {md_escape(d['to'])} |")
        lines.append('')
    else:
        lines += ['无', '']
    lines += ['## 其他字段变化', '']
    for label, title in (
        ('thinkingFormat', 'thinkingFormat'),
        ('supportsLongCacheRetention', 'supportsLongCacheRetention'),
        ('headers', 'headers'),
        ('requiresNonNullAssistantContent', 'requiresNonNullAssistantContent'),
        ('requiresToolsWithToolHistory', 'requiresToolsWithToolHistory'),
        ('protocol', 'protocol'),
        ('input', 'input'),
        ('promptCacheKeyMode', 'promptCacheKeyMode'),
        ('thinkingConfig', 'thinkingConfig'),
        ('requiresToolCallId', 'requiresToolCallId'),
        ('cost', 'cost'),
        ('inputLimits', 'inputLimits'),
        ('supportsStrictMode', 'supportsStrictMode'),
        ('thinkingTokenBudgetField', 'thinkingTokenBudgetField'),
    ):
        rows = [c for c in changes['changed'] if label in c['changes']]
        lines.append(f'- {title}: {len(rows)} 个模型' + ('' if not rows else '（明细见 JSON）'))
    lines += ['', '## 未进入目录表的上游字段（仅报告，未同步）', '',
              '下列上游字段有变化，但 DSH-N 的目录表 / 线协议并未消费，因此不写入 `provider_catalog_table.cpp`；本报告将它们记入 `changed`，明细见 JSON：', '']
    lines.append(f"- `cost`: {summary['cost_changed']} 个模型")
    lines.append(f"- `inputLimits`: {summary['input_limits_changed']} 个模型")
    lines.append(f"- `compat.supportsStrictMode`: {summary['supports_strict_mode_changed']} 个模型")
    lines.append(f"- `compat.thinkingTokenBudgetField`: {summary['thinking_token_budget_field_changed']} 个模型")
    lines += ['', '## 新增的 Google compat 声明', '']
    lines += ['pi-ai 1.11.0 的 Google 协议模型在目录中显式声明 `thinkingConfig` 与 `requiresToolCallId`。DSH-N 将这两列保存进目录表并用于 Gemini 请求序列化。', '']
    lines.append(f"- thinkingConfig: budget={summary['google_thinking_config'].get('budget', 0)}, level={summary['google_thinking_config'].get('level', 0)}")
    lines.append(f"- requiresToolCallId: true={summary['google_requires_tool_call_id'].get('true', 0)}, false={summary['google_requires_tool_call_id'].get('false', 0)}")
    lines += ['', f"共 {len(changes['google_compat'])} 条模型级声明，逐条见 JSON `google_compat`。", '']
    return '\n'.join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true', help='只校验生成结果与仓库文件一致，不写文件')
    args = parser.parse_args()
    manifest = json.loads((PI_AI_DIR / 'manifest.json').read_text(encoding='utf-8'))
    verify_inputs(manifest)
    catalog = build_catalog(manifest)
    table = render_table(catalog)
    baseline = baseline_models(BASELINE_PATH)
    changes = compute_changes(catalog, baseline)
    changes_json = json.dumps(changes, ensure_ascii=False, indent=2) + '\n'
    changes_md = render_changes_md(changes)
    outputs = {
        TABLE_PATH: table,
        CHANGES_JSON_PATH: changes_json,
        CHANGES_MD_PATH: changes_md,
    }
    if args.check:
        stale = [str(path.relative_to(REPO_ROOT)) for path, text in outputs.items()
                 if not path.exists() or path.read_text(encoding='utf-8') != text]
        if stale:
            print('provider catalog: stale generated files: ' + ', '.join(stale))
            return 1
        print('provider catalog: generated files are up to date')
        return 0
    changed_files = []
    for path, text in outputs.items():
        old_text = path.read_text(encoding='utf-8') if path.exists() else None
        if old_text != text:
            with path.open('w', encoding='utf-8', newline='\n') as fh:
                fh.write(text)
            changed_files.append(str(path.relative_to(REPO_ROOT)).replace('\\', '/'))
    s = changes['summary']
    print(f"provider catalog: {changes['to']['providers']} providers, {changes['to']['models']} models")
    print(f"delta: -{s['models_removed']} / +{s['models_added']} models; contextWindow {s['context_window_changed']}; "
          f"maxTokens {s['max_tokens_changed']}; reasoningEfforts {s['reasoning_effort_changed']}")
    print('updated: ' + (', '.join(changed_files) if changed_files else 'none (idempotent)'))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
