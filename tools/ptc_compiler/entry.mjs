// DSH-N PTC 与 Workflow TypeScript 编译器入口（打包为单文件供 QuickJS-NG 内部编译上下文调用）
import { getLineInfo, parse as acornParse } from 'acorn';
import { transform as sucraseTransform } from 'sucrase';
import { parse as sucraseParse } from 'sucrase/dist/esm/parser/index.js';
import { TokenType } from 'sucrase/dist/esm/parser/tokenizer/types.js';
import { ContextualKeyword } from 'sucrase/dist/esm/parser/tokenizer/keywords.js';

const RESERVED_PREFIX = '__$dsh_';
const VARS_PARAM = `${RESERVED_PREFIX}vars`;
const CAPTURE_PARAM = `${RESERVED_PREFIX}capture`;

function formatSyntaxError(code, filename, offset, message) {
  const safeOffset = Math.max(0, Math.min(offset, code.length));
  const { line, column } = getLineInfo(code, safeOffset);
  const lineStart = safeOffset - column;
  const rest = code.slice(lineStart);
  const nl = rest.search(/[\r\n\u2028\u2029]/);
  const lineText = nl < 0 ? rest : rest.slice(0, nl);
  return `${filename}:${line}:${column + 1}\n${lineText}\n${' '.repeat(column)}^\nSyntaxError: ${message}`;
}

// 校验并拒绝不可擦除 TypeScript 语法（非 ambient 的 enum 与 namespace）
function assertErasableTypeScript(code, filename) {
  let parsed;
  try {
    parsed = sucraseParse(code, false, true, false);
  } catch (err) {
    const pos = typeof err?.pos === 'number' ? err.pos : 0;
    const detail = String(err?.message ?? err).replace(/ \(\d+:\d+\)$/, '');
    throw formatSyntaxError(code, filename, pos, detail);
  }
  const tokens = parsed.tokens;
  for (let i = 0; i < tokens.length; ++i) {
    const t = tokens[i];
    const prev = i > 0 ? tokens[i - 1] : null;
    const prevIsDeclare = prev !== null && prev.contextualKeyword === ContextualKeyword._declare;
    const prevIsConstDeclare =
      i > 1 &&
      prev !== null &&
      prev.type === TokenType._const &&
      tokens[i - 2].contextualKeyword === ContextualKeyword._declare;
    if (t.type === TokenType._enum && !t.isType && !prevIsDeclare && !prevIsConstDeclare) {
      throw formatSyntaxError(
        code,
        filename,
        t.start,
        'TypeScript `enum` is not supported (erasable TypeScript syntax only; use union types or `as const` objects)'
      );
    }
    if (t.contextualKeyword === ContextualKeyword._namespace && t.isType && !prevIsDeclare) {
      throw formatSyntaxError(
        code,
        filename,
        t.start,
        'TypeScript `namespace` is not supported (erasable TypeScript syntax only)'
      );
    }
  }
}

function stripTypeScript(code, filename) {
  assertErasableTypeScript(code, filename);
  try {
    return sucraseTransform(code, {
      transforms: ['typescript'],
      disableESTransforms: true,
    }).code;
  } catch (err) {
    const pos = typeof err?.pos === 'number' ? err.pos : 0;
    const detail = String(err?.message ?? err).replace(/ \(\d+:\d+\)$/, '');
    throw formatSyntaxError(code, filename, pos, detail);
  }
}

function collectPatternNames(pattern, visit) {
  if (!pattern) return;
  switch (pattern.type) {
    case 'Identifier':
      visit(pattern.name);
      break;
    case 'ObjectPattern':
      for (const prop of pattern.properties) {
        collectPatternNames(prop.type === 'RestElement' ? prop.argument : prop.value, visit);
      }
      break;
    case 'ArrayPattern':
      for (const elem of pattern.elements) {
        if (elem !== null) collectPatternNames(elem, visit);
      }
      break;
    case 'RestElement':
      collectPatternNames(pattern.argument, visit);
      break;
    case 'AssignmentPattern':
      collectPatternNames(pattern.left, visit);
      break;
    default:
      break;
  }
}

function scanTopLevelDeclarations(jsCode, filename) {
  let ast;
  try {
    ast = acornParse(jsCode, {
      ecmaVersion: 'latest',
      sourceType: 'script',
      allowAwaitOutsideFunction: true,
    });
  } catch (err) {
    const pos = typeof err?.pos === 'number' ? err.pos : 0;
    const rawMsg = String(err?.message ?? err).replace(/ \(\d+:\d+\)$/, '');
    const msg =
      rawMsg === "'return' outside of function"
        ? 'Illegal top-level return statement (use inspect(...) to emit results)'
        : rawMsg;
    throw formatSyntaxError(jsCode, filename, pos, msg);
  }

  const decls = new Map();
  const declare = (name, kind) => {
    if (kind === 'var' && decls.get(name) === 'function') return;
    decls.set(name, kind);
  };

  // 递归扫描顶层块/控制流中会提升至函数顶层作用域的 var 声明
  const collectHoistedVars = (stmt) => {
    if (!stmt) return;
    switch (stmt.type) {
      case 'VariableDeclaration':
        if (stmt.kind === 'var') {
          for (const d of stmt.declarations) collectPatternNames(d.id, (n) => declare(n, 'var'));
        }
        break;
      case 'BlockStatement':
        for (const s of stmt.body) collectHoistedVars(s);
        break;
      case 'IfStatement':
        collectHoistedVars(stmt.consequent);
        if (stmt.alternate) collectHoistedVars(stmt.alternate);
        break;
      case 'ForStatement':
        if (stmt.init?.type === 'VariableDeclaration') collectHoistedVars(stmt.init);
        collectHoistedVars(stmt.body);
        break;
      case 'ForInStatement':
      case 'ForOfStatement':
        if (stmt.left?.type === 'VariableDeclaration') collectHoistedVars(stmt.left);
        collectHoistedVars(stmt.body);
        break;
      case 'WhileStatement':
      case 'DoWhileStatement':
      case 'LabeledStatement':
      case 'WithStatement':
        collectHoistedVars(stmt.body);
        break;
      case 'TryStatement':
        collectHoistedVars(stmt.block);
        if (stmt.handler) collectHoistedVars(stmt.handler.body);
        if (stmt.finalizer) collectHoistedVars(stmt.finalizer);
        break;
      case 'SwitchStatement':
        for (const c of stmt.cases) {
          for (const s of c.consequent) collectHoistedVars(s);
        }
        break;
      default:
        break;
    }
  };

  for (const stmt of ast.body) {
    switch (stmt.type) {
      case 'VariableDeclaration': {
        const kind = stmt.kind === 'var' || stmt.kind === 'let' ? stmt.kind : 'const';
        for (const d of stmt.declarations) collectPatternNames(d.id, (n) => declare(n, kind));
        break;
      }
      case 'FunctionDeclaration':
        if (stmt.id) declare(stmt.id.name, 'function');
        break;
      case 'ClassDeclaration':
        if (stmt.id) declare(stmt.id.name, 'class');
        break;
      default:
        collectHoistedVars(stmt);
        break;
    }
  }
  return decls;
}

// 编译 PTC Scoped REPL 程序：擦除 TS 类型 + 构造无闭包链残留的顶层变量持久化包装函数
globalThis.__dshCompilePtc = function compilePtc(code, prevBindingsJson) {
  const filename = '<run_code>';
  try {
    if (code.startsWith('#!')) {
      throw formatSyntaxError(code, filename, 0, 'Hashbang lines are not supported');
    }
    const reservedIdx = code.indexOf(RESERVED_PREFIX);
    if (reservedIdx >= 0) {
      throw formatSyntaxError(code, filename, reservedIdx, `Identifier prefix '${RESERVED_PREFIX}' is reserved`);
    }

    const stripped = stripTypeScript(code, filename);
    const decls = scanTopLevelDeclarations(stripped, filename);
    const prevList = prevBindingsJson ? JSON.parse(prevBindingsJson) : [];

    // 仅拷贝本程序未用 let/const/class/function 重声明的既有变量；var 重声明保留旧值起点
    const copies = [];
    const allNames = [];
    const seen = new Set();
    for (const item of prevList) {
      const name = item.name;
      const prevKind = item.kind || 'let';
      const curKind = decls.get(name);
      if (curKind === undefined || curKind === 'var') {
        const kw = prevKind === 'var' || curKind === 'var' ? 'var' : 'let';
        copies.push(`${kw} ${name} = ${VARS_PARAM}[${JSON.stringify(name)}];`);
        if (!seen.has(name)) {
          seen.add(name);
          allNames.push({ name, kind: curKind ?? prevKind });
        }
      }
    }
    for (const [name, kind] of decls.entries()) {
      if (!seen.has(name)) {
        seen.add(name);
        allNames.push({ name, kind });
      }
    }

    const captureCode =
      allNames.length === 0
        ? ''
        : `${CAPTURE_PARAM}.push(${allNames
            .map(({ name, kind }) => `[${JSON.stringify(name)}, ${JSON.stringify(kind)}, () => ${name}]`)
            .join(', ')});`;

    // 单行前缀 + 换行，保证用户代码从第 2 行起与原始 TS 行号固定差 1
    const prefix = `(function(${VARS_PARAM}, ${CAPTURE_PARAM}) { return async function() { "use strict"; ${copies.join(' ')} ${captureCode}`;
    const wrapped = `${prefix}\n${stripped}\n}; })`;
    return JSON.stringify({ ok: true, code: wrapped });
  } catch (err) {
    return JSON.stringify({ ok: false, error: typeof err === 'string' ? err : String(err?.message ?? err) });
  }
};

// 编译 Workflow 异步函数体：支持可擦除 TypeScript、顶层 await 与顶层 return
globalThis.__dshCompileWorkflow = function compileWorkflow(code) {
  const filename = '<workflow>';
  try {
    if (code.startsWith('#!')) {
      throw formatSyntaxError(code, filename, 0, 'Hashbang lines are not supported');
    }
    const stripped = stripTypeScript(code, filename);
    const wrapped = `(async function __dsh_workflow__() {\n${stripped}\n})`;
    try {
      acornParse(wrapped, { ecmaVersion: 'latest', sourceType: 'script' });
    } catch (err) {
      const rawPos = typeof err?.pos === 'number' ? err.pos : 0;
      const headerLen = '(async function __dsh_workflow__() {\n'.length;
      const pos = Math.max(0, rawPos - headerLen);
      const msg = String(err?.message ?? err).replace(/ \(\d+:\d+\)$/, '');
      throw formatSyntaxError(stripped, filename, pos, msg);
    }
    return JSON.stringify({ ok: true, code: wrapped });
  } catch (err) {
    return JSON.stringify({ ok: false, error: typeof err === 'string' ? err : String(err?.message ?? err) });
  }
};
