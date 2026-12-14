#pragma once

#include "agent/ptc_runtime.h"
#include "quickjs.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <string_view>

namespace dsh::exec {

// JSON 与 QuickJS 值双向转换（strict_lossless=true 时拒绝 NaN/Infinity/函数/Symbol/BigInt/非纯对象/循环引用）
JSValue jsonToJs(JSContext* ctx, const nlohmann::json& j);
bool jsToJson(JSContext* ctx,
              JSValueConst val,
              nlohmann::json& out,
              std::string& err,
              bool strict_lossless = false);

// 格式化 QuickJS 异常与堆栈（line_offset 用于抵消 Scoped REPL 包装前缀行偏移）
std::string formatJsException(JSContext* ctx, JSValueConst exc, int line_offset = 0);

// 识别异常是否属于内存超限或引擎不可捕获硬中断
bool isJsOomException(JSContext* ctx, JSValueConst exc);

// 从 JS 字符串读取 UTF-8 文本
std::string jsToStdString(JSContext* ctx, JSValueConst val);

// 排空当前 QuickJS 微任务队列；遇到 OOM 或外部中止信号时返回 false 并置位 oom_tripped
bool drainPendingJsJobs(JSRuntime* rt,
                        JSContext* fallback_ctx,
                        const std::function<bool()>& should_stop,
                        bool& oom_tripped);

// 安全结算单个 Promise resolve/reject 回调（接管并释放 arg_owned，自动拦截 JS_EXCEPTION 与 OOM）
bool settleJsPromise(JSContext* ctx, JSValueConst cb_fn, JSValue arg_owned, bool& oom_tripped);

// 在当前 JSContext 安装 PTC 基础运行时（ToolCallError / Image / inspect / console / tools Proxy / __ptc_vars）
bool installPtcJsBootstrap(JSContext* ctx);

// 将宿主工具成功结果包装为 JS 值（Image 实例或带 WeakMap 纯文本关联的干净 JSON 对象）
JSValue wrapPtcToolSuccessValue(JSContext* ctx, const agent::PtcSubCallOutcome& outcome);

// 构造 ToolCallError(toolName, message) 实例
JSValue makeJsToolCallError(JSContext* ctx, std::string_view tool_name, std::string_view message);

}  // namespace dsh::exec
