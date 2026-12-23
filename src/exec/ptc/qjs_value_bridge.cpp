#include "exec/ptc/qjs_value_bridge.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <vector>

namespace dsh::exec {

namespace {

constexpr int kMaxJsonDepth = 32;

bool jsToJsonImpl(JSContext* ctx,
                  JSValueConst val,
                  nlohmann::json& out,
                  std::string& err,
                  bool strict_lossless,
                  const void* plain_obj_proto,
                  int depth,
                  std::vector<const void*>& ancestors) {
  if (depth > kMaxJsonDepth) {
    if (strict_lossless) {
      err = "JSON nesting depth exceeded limit";
      return false;
    }
    out = "<max-depth>";
    return true;
  }

  if (JS_IsNull(val)) {
    out = nullptr;
    return true;
  }
  if (JS_IsUndefined(val)) {
    if (strict_lossless) {
      err = "undefined is not lossless JSON";
      return false;
    }
    out = nullptr;
    return true;
  }
  if (JS_IsBool(val)) {
    out = (JS_ToBool(ctx, val) != 0);
    return true;
  }
  if (JS_IsBigInt(val)) {
    if (strict_lossless) {
      err = "BigInt is not lossless JSON";
      return false;
    }
    out = jsToStdString(ctx, val);
    return true;
  }
  if (JS_IsSymbol(val)) {
    if (strict_lossless) {
      err = "Symbol is not lossless JSON";
      return false;
    }
    out = jsToStdString(ctx, val);
    return true;
  }
  if (JS_IsString(val)) {
    out = jsToStdString(ctx, val);
    return true;
  }
  if (JS_IsNumber(val)) {
    if (JS_VALUE_GET_TAG(val) == JS_TAG_INT) {
      int32_t iv = 0;
      JS_ToInt32(ctx, &iv, val);
      out = iv;
      return true;
    }
    double dv = 0.0;
    if (JS_ToFloat64(ctx, &dv, val) < 0) {
      err = "failed to convert number";
      return false;
    }
    if (!std::isfinite(dv)) {
      if (strict_lossless) {
        err = "non-finite number (NaN/Infinity) is not lossless JSON";
        return false;
      }
      out = nullptr;
      return true;
    }
    // 整数范围内的精确整数保持为 int64，避免整数参数被序列化为 1.0
    const double trunc_v = std::trunc(dv);
    if (dv == trunc_v && dv >= -9007199254740991.0 && dv <= 9007199254740991.0) {
      out = static_cast<int64_t>(trunc_v);
    } else {
      out = dv;
    }
    return true;
  }
  if (JS_IsFunction(ctx, val)) {
    if (strict_lossless) {
      err = "function is not lossless JSON";
      return false;
    }
    out = "<function>";
    return true;
  }

  if (JS_IsObject(val)) {
    const void* ptr = JS_VALUE_GET_PTR(val);
    if (std::find(ancestors.begin(), ancestors.end(), ptr) != ancestors.end()) {
      if (strict_lossless) {
        err = "circular object reference is not lossless JSON";
        return false;
      }
      out = "<circular>";
      return true;
    }
    ancestors.push_back(ptr);
    struct AncestorGuard {
      std::vector<const void*>& vec;
      ~AncestorGuard() { vec.pop_back(); }
    } guard{ancestors};

    if (JS_IsArray(val)) {
      JSValue len_v = JS_GetPropertyStr(ctx, val, "length");
      int64_t len = 0;
      const bool ok_len = !JS_IsException(len_v) && JS_ToInt64(ctx, &len, len_v) == 0 && len >= 0;
      JS_FreeValue(ctx, len_v);
      if (!ok_len) {
        err = "failed to read array length";
        return false;
      }
      nlohmann::json arr = nlohmann::json::array();
      for (int64_t i = 0; i < len; ++i) {
        JSValue elem = JS_GetPropertyUint32(ctx, val, static_cast<uint32_t>(i));
        if (JS_IsException(elem)) {
          err = "failed to read array element";
          return false;
        }
        nlohmann::json item;
        const bool ok = jsToJsonImpl(ctx, elem, item, err, strict_lossless, plain_obj_proto, depth + 1, ancestors);
        JS_FreeValue(ctx, elem);
        if (!ok) return false;
        arr.push_back(std::move(item));
      }
      out = std::move(arr);
      return true;
    }

    // 严格无损模式下仅接受纯字面量对象（Object.prototype 或 null 原型），拒绝 Date/RegExp/Map/Set/Error/Image 等
    if (strict_lossless) {
      JSValue proto = JS_GetPrototype(ctx, val);
      if (JS_IsException(proto)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        err = "failed to inspect object prototype";
        return false;
      }
      const bool is_plain = JS_IsNull(proto) ||
                            (plain_obj_proto != nullptr && JS_IsObject(proto) &&
                             JS_VALUE_GET_PTR(proto) == plain_obj_proto);
      JS_FreeValue(ctx, proto);
      if (!is_plain) {
        err = "non-plain object (Date/RegExp/Map/Set/Error/class instance) is not lossless JSON";
        return false;
      }
    }

    JSPropertyEnum* ptab = nullptr;
    uint32_t plen = 0;
    if (JS_GetOwnPropertyNames(ctx, &ptab, &plen, val, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
      err = "failed to enumerate object keys";
      return false;
    }
    struct PropGuard {
      JSContext* c;
      JSPropertyEnum* tab;
      uint32_t len;
      ~PropGuard() { JS_FreePropertyEnum(c, tab, len); }
    } pguard{ctx, ptab, plen};

    nlohmann::json obj = nlohmann::json::object();
    for (uint32_t i = 0; i < plen; ++i) {
      const char* key_c = JS_AtomToCString(ctx, ptab[i].atom);
      if (!key_c) continue;
      std::string key(key_c);
      JS_FreeCString(ctx, key_c);

      JSValue prop = JS_GetProperty(ctx, val, ptab[i].atom);
      if (JS_IsException(prop)) {
        err = "failed to read property '" + key + "'";
        return false;
      }
      // 遵循 JSON.stringify 语义：对象的 undefined 属性自动省略
      if (JS_IsUndefined(prop)) {
        JS_FreeValue(ctx, prop);
        continue;
      }
      nlohmann::json prop_json;
      const bool ok = jsToJsonImpl(ctx, prop, prop_json, err, strict_lossless, plain_obj_proto, depth + 1, ancestors);
      JS_FreeValue(ctx, prop);
      if (!ok) return false;
      obj[std::move(key)] = std::move(prop_json);
    }
    out = std::move(obj);
    return true;
  }

  out = nullptr;
  return true;
}

// 调整堆栈中 <run_code>:N 与 <workflow>:N 的行号偏移，使其对应用户原始 TS 源码行号
std::string shiftStackLineNumbers(std::string_view text, int line_offset) {
  if (line_offset == 0 || text.empty()) return std::string(text);
  std::string out;
  out.reserve(text.size());
  size_t pos = 0;
  auto matchTag = [&](std::string_view tag) -> bool {
    return pos + tag.size() <= text.size() && text.substr(pos, tag.size()) == tag;
  };
  while (pos < text.size()) {
    std::string_view matched;
    if (matchTag("<run_code>:")) matched = "<run_code>:";
    else if (matchTag("<workflow>:")) matched = "<workflow>:";
    if (!matched.empty()) {
      out.append(matched);
      pos += matched.size();
      size_t num_end = pos;
      while (num_end < text.size() && text[num_end] >= '0' && text[num_end] <= '9') ++num_end;
      if (num_end > pos) {
        int line = 0;
        for (size_t k = pos; k < num_end; ++k) line = line * 10 + (text[k] - '0');
        out.append(std::to_string(std::max(1, line - line_offset)));
        pos = num_end;
        continue;
      }
    }
    out.push_back(text[pos++]);
  }
  return out;
}

constexpr const char* kPtcBootstrapJs = R"JS(
(() => {
  const IMAGE_TAG = Symbol.for('dsh.ptc.Image');
  const rawToolText = new WeakMap();

  class ToolCallError extends Error {
    constructor(toolName, message) {
      super(String(message ?? 'Tool call failed'));
      this.name = 'ToolCallError';
      this.toolName = String(toolName ?? '');
    }
  }

  class Image {
    constructor(info) {
      this[IMAGE_TAG] = true;
      this.attachmentId = String(info?.attachmentId ?? '');
      this.path = String(info?.path ?? '');
      this.width = Number(info?.width ?? 0);
      this.height = Number(info?.height ?? 0);
      this.mediaType = String(info?.mediaType ?? 'image/png');
      Object.freeze(this);
    }
  }

  function isImage(v) {
    return v !== null && typeof v === 'object' && v[IMAGE_TAG] === true;
  }

  function formatAny(v, seen, depth, collectImages) {
    if (v === null) return 'null';
    if (v === undefined) return 'undefined';
    const t = typeof v;
    if (t === 'string') return JSON.stringify(v);
    if (t === 'number' || t === 'boolean' || t === 'bigint') return String(v);
    if (t === 'symbol') return v.toString();
    if (t === 'function') return `[Function: ${v.name || 'anonymous'}]`;
    if (isImage(v)) {
      if (collectImages) {
        globalThis.__ptc_host.inspectImage(v.attachmentId, v.mediaType);
      }
      return `[Image ${v.width}x${v.height} ${v.path || v.attachmentId}]`;
    }
    if (v instanceof Error) {
      return v.stack ? String(v.stack) : `${v.name}: ${v.message}`;
    }
    if (v instanceof Date) return v.toISOString();
    if (v instanceof RegExp) return v.toString();
    if (seen.has(v)) return '[Circular]';
    if (depth > 8) return Array.isArray(v) ? '[Array]' : '[Object]';

    seen.add(v);
    try {
      if (v instanceof Map) {
        const items = [];
        for (const [mk, mv] of v.entries()) {
          items.push(`${formatAny(mk, seen, depth + 1, collectImages)} => ${formatAny(mv, seen, depth + 1, collectImages)}`);
        }
        return `Map(${v.size}) { ${items.join(', ')} }`;
      }
      if (v instanceof Set) {
        const items = [];
        for (const sv of v.values()) items.push(formatAny(sv, seen, depth + 1, collectImages));
        return `Set(${v.size}) { ${items.join(', ')} }`;
      }
      if (Array.isArray(v)) {
        if (v.length === 0) return '[]';
        const pad = '  '.repeat(depth + 1);
        const closePad = '  '.repeat(depth);
        const parts = v.map((item) => `${pad}${formatAny(item, seen, depth + 1, collectImages)}`);
        return `[\n${parts.join(',\n')}\n${closePad}]`;
      }
      const keys = Object.keys(v);
      if (keys.length === 0) return '{}';
      const pad = '  '.repeat(depth + 1);
      const closePad = '  '.repeat(depth);
      const parts = keys.map((k) => `${pad}${JSON.stringify(k)}: ${formatAny(v[k], seen, depth + 1, collectImages)}`);
      return `{\n${parts.join(',\n')}\n${closePad}}`;
    } finally {
      seen.delete(v);
    }
  }

  function inspect(...values) {
    let textGroup = [];
    const flushGroup = () => {
      if (textGroup.length > 0) {
        globalThis.__ptc_host.inspectText(textGroup.join(' '));
        textGroup = [];
      }
    };
    for (const v of values) {
      if (isImage(v)) {
        flushGroup();
        globalThis.__ptc_host.inspectImage(v.attachmentId, v.mediaType);
        continue;
      }
      if (v !== null && typeof v === 'object' && rawToolText.has(v)) {
        flushGroup();
        const associated = rawToolText.get(v);
        if (associated) globalThis.__ptc_host.inspectText(associated);
        continue;
      }
      if (typeof v === 'string') {
        textGroup.push(v);
      } else {
        textGroup.push(formatAny(v, new WeakSet(), 0, true));
      }
    }
    flushGroup();
  }

  const formatConsole = (args) =>
    args.map((a) => (typeof a === 'string' ? a : formatAny(a, new WeakSet(), 0, false))).join(' ') + '\n';

  const consoleObj = {
    log: (...a) => globalThis.__ptc_host.print(formatConsole(a)),
    info: (...a) => globalThis.__ptc_host.print(formatConsole(a)),
    warn: (...a) => globalThis.__ptc_host.print(formatConsole(a)),
    error: (...a) => globalThis.__ptc_host.print(formatConsole(a)),
    debug: (...a) => globalThis.__ptc_host.print(formatConsole(a)),
  };

  const toolsProxy = new Proxy(Object.create(null), {
    get(_target, prop) {
      if (typeof prop !== 'string' || prop === 'then') return undefined;
      return (args) => globalThis.__ptc_host.invoke(prop, args);
    },
  });

  globalThis.ToolCallError = ToolCallError;
  globalThis.Image = Image;
  globalThis.inspect = inspect;
  globalThis.console = consoleObj;
  globalThis.tools = toolsProxy;
  globalThis.__ptc_vars = Object.create(null);
  globalThis.__ptc_wrap_tool_result = (value, rawText, imageInfo) => {
    if (imageInfo) return new Image(imageInfo);
    if (value !== null && typeof value === 'object' && typeof rawText === 'string' && rawText.length > 0) {
      rawToolText.set(value, rawText);
    }
    return value;
  };
})();
)JS";

}  // namespace

std::string jsToStdString(JSContext* ctx, JSValueConst val) {
  size_t len = 0;
  const char* str = JS_ToCStringLen(ctx, &len, val);
  if (!str) return {};
  std::string out(str, len);
  JS_FreeCString(ctx, str);
  return out;
}

JSValue jsonToJs(JSContext* ctx, const nlohmann::json& j) {
  if (j.is_null()) return JS_NULL;
  if (j.is_boolean()) return JS_NewBool(ctx, j.get<bool>());
  if (j.is_number_unsigned()) {
    const uint64_t u = j.get<uint64_t>();
    if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return JS_NewInt64(ctx, static_cast<int64_t>(u));
    }
    return JS_NewFloat64(ctx, static_cast<double>(u));
  }
  if (j.is_number_integer()) return JS_NewInt64(ctx, j.get<int64_t>());
  if (j.is_number_float()) return JS_NewFloat64(ctx, j.get<double>());
  if (j.is_string()) {
    const auto& s = j.get_ref<const std::string&>();
    return JS_NewStringLen(ctx, s.data(), s.size());
  }
  if (j.is_array()) {
    JSValue arr = JS_NewArray(ctx);
    if (JS_IsException(arr)) return arr;
    for (size_t i = 0; i < j.size(); ++i) {
      JSValue elem = jsonToJs(ctx, j[i]);
      if (JS_IsException(elem)) {
        JS_FreeValue(ctx, arr);
        return elem;
      }
      if (JS_DefinePropertyValueUint32(ctx, arr, static_cast<uint32_t>(i), elem, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, arr);
        return JS_EXCEPTION;
      }
    }
    return arr;
  }
  if (j.is_object()) {
    JSValue obj = JS_NewObject(ctx);
    if (JS_IsException(obj)) return obj;
    for (auto it = j.begin(); it != j.end(); ++it) {
      JSValue prop = jsonToJs(ctx, it.value());
      if (JS_IsException(prop)) {
        JS_FreeValue(ctx, obj);
        return prop;
      }
      if (JS_DefinePropertyValueStr(ctx, obj, it.key().c_str(), prop, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
      }
    }
    return obj;
  }
  return JS_NULL;
}

bool jsToJson(JSContext* ctx,
              JSValueConst val,
              nlohmann::json& out,
              std::string& err,
              bool strict_lossless) {
  const void* plain_obj_proto = nullptr;
  if (strict_lossless) {
    JSValue probe = JS_NewObject(ctx);
    if (!JS_IsException(probe)) {
      JSValue proto = JS_GetPrototype(ctx, probe);
      if (JS_IsObject(proto)) plain_obj_proto = JS_VALUE_GET_PTR(proto);
      JS_FreeValue(ctx, proto);
      JS_FreeValue(ctx, probe);
    } else {
      JS_FreeValue(ctx, JS_GetException(ctx));
    }
  }
  std::vector<const void*> ancestors;
  ancestors.reserve(8);
  return jsToJsonImpl(ctx, val, out, err, strict_lossless, plain_obj_proto, 0, ancestors);
}

bool drainPendingJsJobs(JSRuntime* rt,
                        JSContext* fallback_ctx,
                        const std::function<bool()>& should_stop,
                        bool& oom_tripped) {
  JSContext* job_ctx = nullptr;
  int job_rc = 0;
  while ((job_rc = JS_ExecutePendingJob(rt, &job_ctx)) > 0) {
    if (should_stop && should_stop()) return false;
  }
  if (job_rc < 0) {
    JSContext* err_ctx = job_ctx ? job_ctx : fallback_ctx;
    JSValue exc = JS_GetException(err_ctx);
    if (isJsOomException(err_ctx, exc)) oom_tripped = true;
    JS_FreeValue(err_ctx, exc);
    if (oom_tripped || (should_stop && should_stop())) return false;
  }
  return !(should_stop && should_stop());
}

bool settleJsPromise(JSContext* ctx, JSValueConst cb_fn, JSValue arg_owned, bool& oom_tripped) {
  if (JS_IsException(arg_owned)) {
    JSValue exc = JS_GetException(ctx);
    if (isJsOomException(ctx, exc)) oom_tripped = true;
    JS_FreeValue(ctx, exc);
    return false;
  }
  JSValue call_res = JS_Call(ctx, cb_fn, JS_UNDEFINED, 1, &arg_owned);
  JS_FreeValue(ctx, arg_owned);
  if (JS_IsException(call_res)) {
    JSValue exc = JS_GetException(ctx);
    if (isJsOomException(ctx, exc)) oom_tripped = true;
    JS_FreeValue(ctx, exc);
    return false;
  }
  JS_FreeValue(ctx, call_res);
  return true;
}

bool isJsOomException(JSContext* ctx, JSValueConst exc) {
  const std::string msg = jsToStdString(ctx, exc);
  return msg.find("out of memory") != std::string::npos;
}

std::string formatJsException(JSContext* ctx, JSValueConst exc, int line_offset) {
  std::string msg = jsToStdString(ctx, exc);
  if (msg.empty()) msg = "JavaScript execution error";
  if (JS_IsError(exc) || JS_IsObject(exc)) {
    JSValue stack = JS_GetPropertyStr(ctx, exc, "stack");
    if (!JS_IsUndefined(stack) && !JS_IsNull(stack) && !JS_IsException(stack)) {
      std::string stack_str = jsToStdString(ctx, stack);
      JS_FreeValue(ctx, stack);
      if (!stack_str.empty()) {
        std::string combined = msg + "\n" + stack_str;
        return shiftStackLineNumbers(combined, line_offset);
      }
    } else {
      JS_FreeValue(ctx, stack);
    }
  }
  return shiftStackLineNumbers(msg, line_offset);
}

bool installPtcJsBootstrap(JSContext* ctx) {
  JSValue v = JS_Eval(ctx, kPtcBootstrapJs, std::strlen(kPtcBootstrapJs), "<ptc_bootstrap>", JS_EVAL_TYPE_GLOBAL);
  const bool ok = !JS_IsException(v);
  JS_FreeValue(ctx, v);
  return ok;
}

JSValue wrapPtcToolSuccessValue(JSContext* ctx, const agent::PtcSubCallOutcome& outcome) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue wrap_fn = JS_GetPropertyStr(ctx, global, "__ptc_wrap_tool_result");
  JS_FreeValue(ctx, global);
  if (!JS_IsFunction(ctx, wrap_fn)) {
    JS_FreeValue(ctx, wrap_fn);
    return jsonToJs(ctx, outcome.value);
  }

  JSValue args[3] = {JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED};
  args[0] = outcome.image.has_value() ? JS_NULL : jsonToJs(ctx, outcome.value);
  args[1] = outcome.output.empty()
                ? JS_UNDEFINED
                : JS_NewStringLen(ctx, outcome.output.data(), outcome.output.size());
  if (outcome.image.has_value()) {
    nlohmann::json img_j = {
        {"attachmentId", outcome.image->attachment_id},
        {"path", outcome.image->path},
        {"width", outcome.image->width},
        {"height", outcome.image->height},
        {"mediaType", outcome.image->media_type},
    };
    args[2] = jsonToJs(ctx, img_j);
  }
  if (JS_IsException(args[0]) || JS_IsException(args[1]) || JS_IsException(args[2])) {
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, args[2]);
    JS_FreeValue(ctx, wrap_fn);
    return JS_EXCEPTION;
  }

  JSValue wrapped = JS_Call(ctx, wrap_fn, JS_UNDEFINED, 3, args);
  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, args[2]);
  JS_FreeValue(ctx, wrap_fn);
  return wrapped;
}

JSValue makeJsToolCallError(JSContext* ctx, std::string_view tool_name, std::string_view message) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ctor = JS_GetPropertyStr(ctx, global, "ToolCallError");
  JS_FreeValue(ctx, global);
  if (!JS_IsFunction(ctx, ctor)) {
    JS_FreeValue(ctx, ctor);
    return JS_NewPlainError(ctx, "%.*s: %.*s",
                            static_cast<int>(tool_name.size()), tool_name.data(),
                            static_cast<int>(message.size()), message.data());
  }
  JSValue args[2] = {
      JS_NewStringLen(ctx, tool_name.data(), tool_name.size()),
      JS_NewStringLen(ctx, message.data(), message.size()),
  };
  if (JS_IsException(args[0]) || JS_IsException(args[1])) {
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, ctor);
    return JS_EXCEPTION;
  }
  JSValue err = JS_CallConstructor(ctx, ctor, 2, args);
  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, ctor);
  return err;
}

}  // namespace dsh::exec
