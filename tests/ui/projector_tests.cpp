#include "agent/context_gov.h"
#include "base/utf.h"
#include "compat/session_store.h"
#include "ui/model/quote_markdown.h"
#include "ui/model/session_projector.h"
#include "ui/model/sidebar_search_index.h"
#include "ui/model/shell_card_rules.h"
#include "ui/theme/failure_copy.h"
#include "ui/views/chat/composer_candidate_refresh.h"
#include "ui/views/chat/composer_reference_icon.h"
#include "ui/views/plugins/plugins_workspace_model.h"

#include <nlohmann/json.hpp>

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n';     \
      ++g_failures;                                                                         \
    }                                                                                       \
  } while (0)

dsh::compat::SessionEvent parseLine(std::string_view line) {
  auto res = dsh::compat::SessionStore::parseEventLine(line, 4);
  if (!res.ok()) {
    std::cerr << "[PARSE_ERR] " << res.error().code << ": " << res.error().message << '\n';
  }
  CHECK(res.ok());
  return res.ok() ? std::move(res.value()) : dsh::compat::SessionEvent{};
}

// 通过 tool/call 与 tool/result 事件投影一条 Shell 工具卡，返回接收结果元数据后的展示项
dsh::ui::ChatDisplayItem projectShellCard(const char* tool_name,
                                          const std::string& args_json,
                                          const std::string& meta_json,
                                          const std::string& output_text = "output",
                                          bool is_error = false) {
  using nlohmann::json;
  const json call_event = {
      {"seq", 1},
      {"type", "tool/call"},
      {"time", 1700000001000},
      {"data",
       {{"turn", 1},
        {"step", 1},
        {"callId", "call_shell"},
        {"name", tool_name},
        {"arguments", args_json}}}};
  json content = json::array();
  content.push_back({{"type", "text"}, {"text", output_text}});
  json result_data = {{"turn", 1},
                      {"step", 1},
                      {"message",
                       {{"role", "tool"},
                        {"toolCallId", "call_shell"},
                        {"toolName", tool_name},
                        {"content", std::move(content)}}}};
  if (!meta_json.empty()) result_data["meta"] = json::parse(meta_json);
  if (is_error) result_data["error"] = {{"name", tool_name}, {"code", "TOOL_ERROR"}, {"reason", output_text}};
  const json result_event = {{"seq", 2},
                             {"type", "tool/result"},
                             {"time", 1700000001100},
                             {"data", result_data}};
  std::vector<dsh::compat::SessionEvent> events;
  events.push_back(parseLine(call_event.dump()));
  events.push_back(parseLine(result_event.dump()));
  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.english = false;
  const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);
  for (const auto& item : view.items) {
    if (item.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall) return item;
  }
  CHECK(false);
  return {};
}

// 通过 run_code 与 PTC 派发事件投影一个嵌套 Shell 子调用，返回聚合后的子调用视图
dsh::ui::ToolSubCallView projectPtcShellSubCall(const char* tool_name,
                                                const std::string& args_json,
                                                const std::string& meta_json,
                                                const std::string& output_text,
                                                bool is_error = false) {
  using nlohmann::json;
  const std::string call_id = "call_code";
  const std::string sub_id = "call_code:ptc:1";
  const json args = json::parse(args_json);
  const json call_event = {{ "seq", 1 },
                           { "type", "tool/call" },
                           { "time", 1700000002000 },
                           { "data",
                             { { "turn", 1 },
                               { "step", 1 },
                               { "callId", call_id },
                               { "name", "run_code" },
                               { "arguments", R"J({"code":"await tools.bash({})"})J" } } } };
  json dispatch_start_data = {{ "rootCallId", call_id },
                              { "parentCallId", call_id },
                              { "subCallId", sub_id },
                              { "name", tool_name },
                              { "arguments", args }};
  const json dispatch_start = {{ "seq", 2 },
                               { "type", "tool/ptc-dispatch-start" },
                               { "time", 1700000002100 },
                               { "data", dispatch_start_data }};
  json dispatch_data = dispatch_start_data;
  dispatch_data["isError"] = is_error;
  if (is_error) {
    dispatch_data["error"] = {{"name", tool_name}, {"code", "TOOL_ERROR"}, {"reason", output_text}};
  }
  json content = json::array();
  content.push_back({{"type", "text"}, {"text", output_text}});
  dispatch_data["content"] = std::move(content);
  if (!meta_json.empty()) dispatch_data["meta"] = json::parse(meta_json);
  const json dispatch = {{ "seq", 3 },
                         { "type", "tool/ptc-dispatch" },
                         { "time", 1700000002200 },
                         { "data", dispatch_data }};
  json message = {{ "role", "tool" },
                  { "toolCallId", call_id },
                  { "toolName", "run_code" }};
  message["content"] = json::array({{{"type", "text"}, {"text", "(inspected)"}}});
  const json run_result = {{ "seq", 4 },
                           { "type", "tool/result" },
                           { "time", 1700000002300 },
                           { "data", {{ "turn", 1 }, { "step", 1 }, { "message", std::move(message) }}}};
  std::vector<dsh::compat::SessionEvent> events;
  events.push_back(parseLine(call_event.dump()));
  events.push_back(parseLine(dispatch_start.dump()));
  events.push_back(parseLine(dispatch.dump()));
  events.push_back(parseLine(run_result.dump()));
  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.english = false;
  const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);
  for (const auto& item : view.items) {
    if (item.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && item.tool_name == L"run_code" &&
        !item.sub_calls.empty()) {
      return item.sub_calls[0];
    }
  }
  CHECK(false);
  return {};
}

// 仅投影 tool/ptc-dispatch-start（会话视为 live）：用于断言 PTC 运行中的子调用状态
dsh::ui::ToolSubCallView projectPtcRunningShellSubCall(const char* tool_name, const std::string& args_json) {
  using nlohmann::json;
  const std::string call_id = "call_code";
  const std::string sub_id = "call_code:ptc:1";
  const json args = json::parse(args_json);
  const json call_event = {{"seq", 1},
                           {"type", "tool/call"},
                           {"time", 1700000002000},
                           {"data",
                            {{"turn", 1},
                             {"step", 1},
                             {"callId", call_id},
                             {"name", "run_code"},
                             {"arguments", R"J({"code":"await tools.bash({})"})J"}}}};
  const json dispatch_start = {{"seq", 2},
                               {"type", "tool/ptc-dispatch-start"},
                               {"time", 1700000002100},
                               {"data",
                                {{"rootCallId", call_id},
                                 {"parentCallId", call_id},
                                 {"subCallId", sub_id},
                                 {"name", tool_name},
                                 {"arguments", args}}}};
  std::vector<dsh::compat::SessionEvent> events;
  events.push_back(parseLine(call_event.dump()));
  events.push_back(parseLine(dispatch_start.dump()));
  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.english = false;
  opts.session_live = true;
  const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);
  for (const auto& item : view.items) {
    if (item.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && item.tool_name == L"run_code" &&
        !item.sub_calls.empty()) {
      return item.sub_calls[0];
    }
  }
  CHECK(false);
  return {};
}

void testCompactionDeduplicationAndSurfaceProjection() {
  std::vector<dsh::compat::SessionEvent> events;
  events.push_back(parseLine(R"({"seq":1,"type":"turn/start","time":1700000001000,"data":{"turn":1}})"));
  events.push_back(parseLine(R"({"seq":2,"type":"user/message","time":1700000001000,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"早期第 1 轮问题"}]}})"));
  events.push_back(parseLine(R"({"seq":3,"type":"assistant/message","time":1700000002000,"surfaceOp":"append","data":{"turn":1,"message":{"role":"assistant","content":[{"type":"text","text":"早期第 1 轮回答"}]},"usage":{"inputTokens":100,"outputTokens":50,"cacheReadTokens":80}}})"));

  // 连续两次自动压缩 SurfaceReplace：seq 4 先替换 2..3，随后 seq 7 再替换 4..4，
  // 留下的多条历史 compaction/end 标记 (seq 5, 6) 在投影时应被去重合并为单条 Divider
  events.push_back(parseLine(R"({"seq":4,"type":"user/message","time":1700000003000,"surfaceOp":{"op":"replace","startSeq":2,"endSeq":3},"data":{"role":"user","source":{"kind":"context","id":"compaction-1"},"content":[{"type":"text","text":"摘要1"}]}})"));
  events.push_back(parseLine(R"({"seq":5,"type":"compaction/end","time":1700000003100,"data":{}})"));
  events.push_back(parseLine(R"({"seq":6,"type":"compaction/end","time":1700000004000,"data":{}})"));
  events.push_back(parseLine(R"({"seq":7,"type":"user/message","time":1700000004100,"surfaceOp":{"op":"replace","startSeq":4,"endSeq":4},"data":{"role":"user","source":{"kind":"context","id":"compaction-2"},"content":[{"type":"text","text":"摘要2"}]}})"));

  // 第 2 轮：包含 <system-reminder> 上下文注入 + 推理 + edit Diff + todo_write + deliverables
  events.push_back(parseLine(R"({"seq":8,"type":"turn/start","time":1700000010000,"data":{"turn":2}})"));
  events.push_back(parseLine(R"({"seq":9,"type":"user/message","time":1700000010000,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"<system-reminder>当前环境提示</system-reminder>"}]}})"));
  events.push_back(parseLine(R"({"seq":10,"type":"user/message","time":1700000010500,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"请修改 main.cpp"}]}})"));
  events.push_back(parseLine(R"({"seq":11,"type":"step/start","time":1700000011000,"data":{"step":1}})"));
  events.push_back(parseLine(R"({"seq":12,"type":"assistant/message","time":1700000012000,"surfaceOp":"append","data":{"turn":2,"message":{"role":"assistant","content":[{"type":"thinking","thinking":"先编辑文件并更新待办"},{"type":"tool_use","id":"call_edit_1","name":"edit","input":{"file_path":"E:/ws/src/main.cpp","old_string":"int a = 1;\nint b = 2;","new_string":"int a = 1;\nint b = 42;\nint c = 3;"}},{"type":"tool_use","id":"call_todo_1","name":"todo_write","input":{"todos":[{"content":"重构视图","status":"completed"},{"content":"运行单测","status":"in_progress"}]}}]},"usage":{"inputTokens":1000,"outputTokens":200,"cacheReadTokens":900}}})"));
  events.push_back(parseLine(R"({"seq":13,"type":"tool/call","time":1700000012100,"data":{"toolCallId":"call_edit_1","toolName":"edit","input":{"file_path":"E:/ws/src/main.cpp"}}})"));
  events.push_back(parseLine(R"({"seq":14,"type":"tool/result","time":1700000013000,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"call_edit_1","content":[{"type":"text","text":"Updated src/main.cpp"}]}}})"));
  events.push_back(parseLine(R"({"seq":15,"type":"tool/result","time":1700000013100,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"call_todo_1","content":[{"type":"text","text":"Todos updated"}]}}})"));
  events.push_back(parseLine(R"({"seq":16,"type":"step/start","time":1700000014000,"data":{"step":2}})"));
  events.push_back(parseLine(R"({"seq":17,"type":"assistant/message","time":1700000015000,"surfaceOp":"append","data":{"turn":2,"message":{"role":"assistant","content":[{"type":"text","text":"已完成 `src/main.cpp` 修改。"}]},"usage":{"inputTokens":1200,"outputTokens":100,"cacheReadTokens":1000}}})"));
  events.push_back(parseLine(R"({"seq":18,"type":"deliverables/presented","time":1700000015500,"data":{"turn":2,"files":[{"path":"E:/ws/src/main.cpp","description":"主程序入口"}]}})"));
  events.push_back(parseLine(R"({"seq":19,"type":"turn/end","time":1700000015600,"data":{"turn":2}})"));

  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.step_collapse_timing = "after_turn";
  opts.english = false;

  const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);

  int compaction_count = 0;
  int divider_count = 0;
  int user_count = 0;
  int process_group_count = 0;
  const dsh::ui::ChatDisplayItem* edit_item = nullptr;
  const dsh::ui::ChatDisplayItem* final_assistant = nullptr;
  const dsh::ui::ChatDisplayItem* turn2_tail = nullptr;

  for (const auto& it : view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::Compaction) ++compaction_count;
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::Divider) ++divider_count;
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::User) ++user_count;
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::ProcessGroup) ++process_group_count;
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"edit") edit_item = &it;
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::Assistant && it.turn == 2) final_assistant = &it;
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::TurnTail && it.turn == 2) turn2_tail = &it;
  }

  // 1) 验证无损展示投影：压缩检查点原位渲染为交互式 Compaction 条，空 compaction/end 不制造多余 Divider，且压缩前历史人类提问无损保留
  CHECK(compaction_count == 2);
  CHECK(divider_count == 0);
  CHECK(user_count == 2);
  CHECK(process_group_count >= 1);

  // 2) 验证 edit 工具工作区相对路径剥离与行级 Diff 统计 (+2 / -1)
  CHECK(edit_item != nullptr);
  if (edit_item) {
    CHECK(edit_item->tool_file_path == L"src/main.cpp");
    CHECK(edit_item->diff_added == 2);
    CHECK(edit_item->diff_removed == 1);
    CHECK(edit_item->diff_lang == L"cpp");
  }

  // 3) 验证 Todo 清单解析与轮末 TurnTail 交付物挂载
  CHECK(view.todos.size() == 2);
  if (view.todos.size() == 2) {
    CHECK(view.todos[0].status == L"completed");
    CHECK(view.todos[1].status == L"in_progress");
  }
  CHECK(final_assistant != nullptr);
  CHECK(turn2_tail != nullptr);
  if (turn2_tail) {
    CHECK(turn2_tail->deliverables.size() == 1);
    if (!turn2_tail->deliverables.empty()) {
      CHECK(turn2_tail->deliverables[0].path == L"src/main.cpp");
      CHECK(turn2_tail->deliverables[0].filename == L"main.cpp");
    }
  }

  // 4) 验证轨迹 3 泳道投影（含 tool/result 单行结果回填）与 Token 汇总指标
  CHECK(!view.trajectory_rows.empty());
  bool merged_tool_preview = false;
  for (const auto& tr : view.trajectory_rows) {
    if (tr.lane == 2 && tr.summary.find(L"Updated src/main.cpp") != std::wstring::npos) {
      merged_tool_preview = true;
    }
  }
  CHECK(merged_tool_preview);
  CHECK(view.turn_count == 2);
  CHECK(view.step_count == 2);
  CHECK(view.total_session_tokens == (230 + 2100 + 2300));
  CHECK(view.cache_hit_percent > 40);

  // 5) 验证全量无损 TurnNavigator 轮次导航表：压缩前后所有历史轮次均 loaded=true 并精确锚定到各自 User 气泡
  CHECK(view.turn_nav_items.size() == 2);
  if (view.turn_nav_items.size() == 2) {
    CHECK(view.turn_nav_items[0].turn == 1);
    CHECK(view.turn_nav_items[0].loaded);
    CHECK(view.turn_nav_items[0].prompt == L"早期第 1 轮问题");
    CHECK(view.turn_nav_items[0].response == L"早期第 1 轮回答");
    CHECK(view.items[view.turn_nav_items[0].anchor_item_index].kind == dsh::ui::ChatDisplayItem::Kind::User);

    CHECK(view.turn_nav_items[1].turn == 2);
    CHECK(view.turn_nav_items[1].loaded);
    CHECK(view.turn_nav_items[1].prompt == L"请修改 main.cpp");
    CHECK(view.turn_nav_items[1].response.find(L"src/main.cpp") != std::wstring::npos);
    CHECK(view.items[view.turn_nav_items[1].anchor_item_index].kind == dsh::ui::ChatDisplayItem::Kind::User);
    CHECK(view.items[view.turn_nav_items[1].anchor_item_index].turn == 2);
  }
}

void testEnglishLocalizationAndHelpers() {
  CHECK(dsh::ui::stripWorkspacePrefixUtf8("C:\\workspace\\app\\src\\app.cpp", "C:/workspace/app") == "src/app.cpp");
  CHECK(dsh::ui::guessEditorLanguage(L"foo/bar.tsx") == L"ts");
  CHECK(dsh::ui::guessEditorLanguage(L"CMakeLists.txt") == L"cmake");

  int added = 0, removed = 0;
  dsh::ui::computeLineDiffCounts("a\nb\nc", "a\nx\ny\nc", added, removed);
  CHECK(added == 2 && removed == 1);

  // 验证 collapsePreviewUtf8 在超长空白前缀 + 多字节 UTF-8 跨 raw_cap 边界时绝不产生残缺字节
  const size_t cap_cps = 10;
  const size_t raw_cap = cap_cps * 8 + 64;  // 144 bytes
  std::string padded(raw_cap - 2, ' ');
  padded += "\xF0\x9F\x9A\x80\xE4\xB8\x96\xE7\x95\x8C";  // 🚀(4B 跨 142..145 边界) + 世界
  const std::string collapsed = dsh::ui::collapsePreviewUtf8(padded, cap_cps);
  // 4B Emoji 在边界被安全裁剪，结果仅含空格折叠后空串或合法省略号，往返 UTF-16 无替换符 U+FFFD
  const std::u16string u16 = dsh::utf::utf8ToUtf16(collapsed);
  for (char16_t ch : u16) {
    CHECK(ch != 0xFFFD);
  }
  const std::string normal_cjk = "  第一行标题\n\n   第二行内容  \t 第三行超长文本用于触发五十字符截断测试验证省略号结尾  ";
  const std::string cjk_prev = dsh::ui::collapsePreviewUtf8(normal_cjk, 12);
  CHECK(!cjk_prev.empty());
  CHECK(cjk_prev.find('\n') == std::string::npos);
  CHECK(cjk_prev.ends_with("\xE2\x80\xA6"));  // UTF-8 "…"

  std::vector<dsh::compat::SessionEvent> events;
  events.push_back(parseLine(R"({"seq":1,"type":"turn/start","time":1700000001000,"data":{"turn":1}})"));
  events.push_back(parseLine(R"({"seq":2,"type":"user/message","time":1700000001000,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"Hello"}]}})"));
  events.push_back(parseLine(R"({"seq":3,"type":"assistant/message","time":1700000003000,"surfaceOp":"append","data":{"turn":1,"message":{"role":"assistant","content":[{"type":"thinking","thinking":"Hmm"},{"type":"text","text":"Hi!"}]}}})"));
  events.push_back(parseLine(R"({"seq":4,"type":"turn/end","time":1700000004000,"data":{"turn":1}})"));

  dsh::ui::SessionViewProjector::Options opts;
  opts.english = true;
  const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);
  bool found_en_turn_proc = false;
  for (const auto& it : view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::TurnProcess &&
        it.title.find(L"Completed in") != std::wstring::npos) {
      found_en_turn_proc = true;
    }
  }
  CHECK(found_en_turn_proc);

  // 失败码表映射、诊断保留/隐藏与 TurnError/工具错误结构化投影
  {
    using namespace dsh::ui;
    // 表映射与 HTTP 状态占位替换
    const FailureCopyRule& transport = failureCopyRule("TRANSPORT");
    CHECK(std::wstring(transport.cause_zh) == L"连接模型服务失败");
    CHECK(transport.action_zh != nullptr && std::wstring(transport.action_zh) == L"请检查网络、代理或安全软件后重试");
    CHECK(transport.diagnostic);
    CHECK(!failureCopyRule("MISSING_CREDENTIAL").diagnostic);
    CHECK(!failureCopyRule("AUTH").diagnostic);
    std::string_view status;
    const FailureCopyRule& http = failureCopyRule("HTTP_429", &status);
    CHECK(status == "429");
    CHECK(std::wstring(http.cause_en).find(L"{status}") != std::wstring::npos);
    CHECK(formatFailureCopyText("HTTP_429", true) ==
          L"The model service rejected the request (HTTP 429). Check the base URL and model.");
    CHECK(formatFailureCopyText("HTTP_503", false) ==
          L"模型服务拒绝了请求（HTTP 503），请检查 API 地址和模型");
    // 未知码回退 internal；DSH-N 特有码保留既有语义
    CHECK(formatFailureCopyText("NO_SUCH_CODE", false) ==
          L"DeepSeek Harness 内部出错，请重新发送；多次出现时，请反馈并附上详情");
    CHECK(formatFailureCopyText("ACCOUNT_EXPIRED", false) == L"登录信息已失效，请重新登录 DeepSeek。");
    CHECK(formatFailureCopyText("INTERRUPTED", true) == L"The DSH process exited before this turn finished.");
    CHECK(formatFailureCopyText("ACCOUNT_SIGNED_OUT", false) == L"任务已因退出 DeepSeek 登录而停止。" );
    // diagnostic 规则：false 的码隐藏原文，true 的码原文另起第二行，无码保留原文
    CHECK(formatFailureMessage("AUTH", "sk-secret-raw", true) ==
          L"The API key is invalid or lacks permission. Check the key and base URL in Settings → Models.");
    CHECK(formatFailureMessage("TRANSPORT", "connect ECONNREFUSED", true) ==
          L"Could not connect to the model service. Check your network, proxy, or security software, then try again.\nconnect ECONNREFUSED");
    CHECK(formatFailureMessage("", "raw failure", false) == L"raw failure");

    // TurnError 投影：保留 error_code 与原始 error_message；正文按表渲染并遵循诊断规则
    const auto start = parseLine(R"({"seq":0,"type":"turn/start","time":1700000001000,"data":{"turn":1}})");
    const auto user = parseLine(R"({"seq":1,"type":"user/message","time":1700000001100,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"hi"}]}})");
    const auto turn_end = parseLine(R"({"seq":2,"type":"turn/end","time":1700000001200,"data":{"turn":1,"reason":{"kind":"error","error":{"code":"ACCOUNT_EXPIRED","message":"secret raw token"}}}})");
    SessionViewProjector::Options failure_opts;
    failure_opts.english = false;
    const auto auth_view = SessionViewProjector::projectEvents({start, user, turn_end}, failure_opts);
    const ChatDisplayItem* err_item = nullptr;
    for (const auto& item : auth_view.items) {
      if (item.kind == ChatDisplayItem::Kind::TurnError) { err_item = &item; break; }
    }
    CHECK(err_item != nullptr);
    if (err_item) {
      CHECK(err_item->error_code == L"ACCOUNT_EXPIRED");
      CHECK(err_item->error_message == L"secret raw token");
      CHECK(err_item->title == L"本轮运行失败");
      CHECK(err_item->body == L"登录信息已失效，请重新登录 DeepSeek。");
      CHECK(err_item->body.find(L"secret raw token") == std::wstring::npos);
    }
    // 旧日志无 error 对象时 summary 前缀兜底仍可识别；新日志保留结构化 name/code/reason
    const auto denied = projectShellCard("read_file", "{}", "",
        "The auto-permission reviewer rejected call 1 of your response, so it was not executed.", true);
    CHECK(denied.tool_error_code == L"TOOL_ERROR");
    CHECK(denied.tool_error_reason.find(L"The auto-permission reviewer rejected call 1") != std::wstring::npos);
    {
      using nlohmann::json;
      const json call_event = {{"seq", 0}, {"type", "tool/call"}, {"time", 1700000001000},
          {"data", {{"turn", 1}, {"step", 1}, {"callId", "call_auto"}, {"name", "read_file"}, {"arguments", "{}"}}}};
      const json result_event = {{"seq", 1}, {"type", "tool/result"}, {"time", 1700000001100},
          {"data", {{"turn", 1}, {"step", 1},
              {"message", {{"role", "tool"}, {"toolCallId", "call_auto"}, {"toolName", "read_file"},
                  {"isError", true}, {"content", json::array({{{"type", "text"}, {"text", "The auto-permission reviewer rejected call 1 of your response, so it was not executed. Reason: Needs network"}}})}}},
              {"error", {{"name", "AutoReviewDeniedError"}, {"code", "AUTO_REVIEW_DENIED"}, {"reason", "Needs network\nsecond line"}}}}}};
      const auto view = SessionViewProjector::projectEvents({parseLine(call_event.dump()), parseLine(result_event.dump())}, failure_opts);
      for (const auto& item : view.items) {
        if (item.kind != ChatDisplayItem::Kind::ToolCall) continue;
        CHECK(item.tool_error_name == L"AutoReviewDeniedError");
        CHECK(item.tool_error_code == L"AUTO_REVIEW_DENIED");
        CHECK(item.tool_error_reason == L"Needs network\nsecond line");
      }
    }
  }
}

void testAgentTeamProjectionAndForkIsolation() {
  std::vector<dsh::compat::SessionEvent> events;
  // 1) 历史无 team/mode 但已有合法 team/task v2 时，投影自动视为 enabled=true
  events.push_back(parseLine(R"({"seq":0,"type":"team/task","time":1700000001000,"data":{"version":2,"teamId":"root-1","task":{"id":"task-1","revision":1,"subject":"Schema migration","description":"Add v2 columns","status":"pending","blockedBy":[],"writeScopes":["src/db"]}}})"));
  events.push_back(parseLine(R"({"seq":1,"type":"team/task","time":1700000002000,"data":{"version":2,"teamId":"root-1","task":{"id":"task-2","revision":1,"subject":"API handler","description":"Expose endpoint","status":"pending","blockedBy":["task-1"],"writeScopes":["src/db/queries"]}}})"));
  events.push_back(parseLine(R"({"seq":2,"type":"team/task","time":1700000003000,"data":{"version":2,"teamId":"root-1","task":{"id":"task-1","revision":2,"subject":"Schema migration","description":"Add v2 columns","status":"in_progress","ownerId":"sub-1","ownerName":"worker","blockedBy":[],"writeScopes":["src/db"]}}})"));
  // 2) 历史 /team on 成功回执隐藏，/team invalid 错误回执保留显示
  events.push_back(parseLine(R"({"seq":3,"type":"command/run","time":1700000004000,"data":{"commandId":"c_ok","name":"team","args":"on"}})"));
  events.push_back(parseLine(R"({"seq":4,"type":"command/done","time":1700000004100,"data":{"commandId":"c_ok","kind":"success","text":"Enabled"}})"));
  events.push_back(parseLine(R"({"seq":5,"type":"command/run","time":1700000005000,"data":{"commandId":"c_err","name":"team","args":"foo"}})"));
  events.push_back(parseLine(R"({"seq":6,"type":"command/done","time":1700000005100,"data":{"commandId":"c_err","kind":"error","text":"Use /team on or /team off.\nExtra detail"}})"));

  dsh::ui::SessionViewProjector::Options opts;
  opts.session_id = "root-1";
  opts.english = false;
  const auto root_view = dsh::ui::SessionViewProjector::projectEvents(events, opts);

  CHECK(root_view.agent_team.enabled);
  CHECK(!root_view.agent_team.failure.has_value());
  CHECK(root_view.agent_team.tasks.size() == 2);
  if (root_view.agent_team.tasks.size() == 2) {
    CHECK(root_view.agent_team.tasks[0].id == "task-1");
    CHECK(root_view.agent_team.tasks[0].status == "in_progress");
    CHECK(root_view.agent_team.tasks[0].owner_name.value_or("") == "worker");
    // task-2 被未完成的 task-1 阻塞 (ready=false)，且写范围 src/db/queries 与 in_progress 的 src/db 重叠
    CHECK(root_view.agent_team.tasks[1].id == "task-2");
    CHECK(!root_view.agent_team.tasks[1].ready);
    CHECK(!root_view.agent_team.tasks[1].write_scope_warnings.empty());
  }

  int cmd_items = 0;
  for (const auto& it : root_view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::Command) {
      ++cmd_items;
      CHECK(it.is_error);
      CHECK(it.title == L"智能体团队协作");
      CHECK(it.tool_summary == L"执行失败：Use /team on or /team off.");
    }
  }
  CHECK(cmd_items == 1);

  // 3) 验证普通会话分叉（带 session/end-seed { inherited: true } 且新 session_id 不同）：新分支默认关闭且不混入旧根任务
  events.push_back(parseLine(R"({"seq":7,"type":"team/mode","time":1700000006000,"data":{"enabled":true}})"));
  events.push_back(parseLine(R"({"seq":8,"type":"session/end-seed","time":1700000007000,"data":{"inherited":true}})"));
  dsh::ui::SessionViewProjector::Options fork_opts;
  fork_opts.session_id = "forked-root-2";
  const auto fork_view = dsh::ui::SessionViewProjector::projectEvents(events, fork_opts);
  CHECK(!fork_view.agent_team.enabled);
  CHECK(fork_view.agent_team.tasks.empty());
}

void testV4HeaderCompactionArrayPositionalShadowAndToolCards() {
  std::vector<dsh::compat::SessionEvent> events;
  events.push_back(parseLine(R"({"seq":0,"type":"system/message","time":1700000000100,"surfaceOp":"append","data":{"role":"system","content":[{"type":"text","text":"sys"}]}})"));
  events.push_back(parseLine(R"({"seq":1,"type":"turn/start","time":1700000001000,"data":{"turn":1}})"));
  events.push_back(parseLine(R"({"seq":2,"type":"user/message","time":1700000001100,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"分析仓库"}]}})"));
  events.push_back(parseLine(R"({"seq":3,"type":"step/start","time":1700000001200,"data":{"turn":1,"step":1}})"));
  events.push_back(parseLine(R"({"seq":4,"type":"request/header","time":1700000001250,"data":{"header":{"config":{"provider":"deepseek","model":"deepseek-reasoner"},"tools":[]}}})"));
  events.push_back(parseLine(R"({"seq":5,"type":"assistant/message","time":1700000001500,"surfaceOp":"append","data":{"turn":1,"message":{"role":"assistant","content":[{"type":"tool_use","id":"c_read","name":"read","input":{"file_path":"E:/ws/a.txt"}}]},"usage":{"inputTokens":200,"outputTokens":40}}})"));
  events.push_back(parseLine(R"({"seq":6,"type":"tool/result","time":1700000001600,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"c_read","content":[{"type":"text","text":"very long content to be pruned"}]}}})"));
  events.push_back(parseLine(R"({"seq":7,"type":"assistant/message","time":1700000001700,"surfaceOp":"append","data":{"turn":1,"message":{"role":"assistant","content":[{"type":"text","text":"第 1 轮结论"}]}}})"));
  events.push_back(parseLine(R"({"seq":8,"type":"turn/end","time":1700000001800,"data":{"turn":1}})"));
  // 原位替换首条 user/message (seq 2 -> seq 9)，导致活跃表面序列变为 [0, 9, 5, 6, 7]，使后续压缩出现 startSeq=9 > endSeq=7
  events.push_back(parseLine(R"({"seq":9,"type":"user/message","time":1700000001900,"surfaceOp":{"op":"replace","startSeq":2,"endSeq":2},"data":{"role":"user","content":[{"type":"text","text":"分析仓库（附图已卸载）"}]}})"));

  // V4 压缩：summary 为 ContentBlock[] 数组，且 startSeq=9 > endSeq=7 检验原位切片遮蔽全部 4 条活跃消息 [9, 5, 6, 7]
  events.push_back(parseLine(R"({"seq":10,"type":"compaction/summary","time":1700000002000,"data":{"compactionId":"cmp-v4-1","summary":[{"type":"text","text":"## 1. Primary Request\n分析仓库架构"},{"type":"text","text":"## 8. Next Step\n输出报告"}]}})"));
  events.push_back(parseLine(R"({"seq":11,"type":"user/message","time":1700000002100,"surfaceOp":{"op":"replace","startSeq":9,"endSeq":7},"data":{"role":"user","source":{"kind":"compact-checkpoint","compactionId":"cmp-v4-1"},"content":[{"type":"text","text":"checkpoint"}]}})"));
  events.push_back(parseLine(R"({"seq":12,"type":"compaction/end","time":1700000002200,"data":{"compactionId":"cmp-v4-1"}})"));

  // 第 2 轮：覆盖对齐后的工具契约卡片投影（web_search queries[], subagent_fork, apply_patch input, present title, mcp__<srv>__<tool>）
  events.push_back(parseLine(R"({"seq":13,"type":"turn/start","time":1700000003000,"data":{"turn":2}})"));
  events.push_back(parseLine(R"({"seq":14,"type":"user/message","time":1700000003100,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"继续验证工具卡片"}]}})"));
  events.push_back(parseLine(R"({"seq":15,"type":"step/start","time":1700000003200,"data":{"turn":2,"step":1}})"));
  events.push_back(parseLine(R"({"seq":16,"type":"assistant/message","time":1700000003500,"surfaceOp":"append","data":{"turn":2,"message":{"role":"assistant","content":[{"type":"tool_use","id":"c_ws","name":"web_search","input":{"queries":["cpp20 coroutines","conpty win11"]}},{"type":"tool_use","id":"c_fork","name":"subagent_fork","input":{"agent_type":"auditor","prompt":"Check edge cases"}},{"type":"tool_use","id":"c_patch","name":"apply_patch","input":{"input":"*** Begin Patch\n*** Update File: E:/ws/src/a.cpp\n@@\n-int x = 1;\n+int x = 2;\n*** End Patch"}},{"type":"tool_use","id":"c_mcp","name":"mcp__github__search_code","input":{"q":"SurfaceReplace"}},{"type":"tool_use","id":"c_pres","name":"present","input":{"files":[{"path":"E:/ws/docs/arch.md","title":"架构说明文档","description":"核心架构图"}]}}]},"usage":{"inputTokens":300,"outputTokens":80}}})"));
  events.push_back(parseLine(R"({"seq":17,"type":"tool/result","time":1700000003600,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"c_ws","content":[{"type":"text","text":"ok"}]}}})"));
  events.push_back(parseLine(R"({"seq":18,"type":"tool/result","time":1700000003650,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"c_fork","content":[{"type":"text","text":"ok"}]}}})"));
  events.push_back(parseLine(R"({"seq":19,"type":"tool/result","time":1700000003700,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"c_patch","content":[{"type":"text","text":"ok"}]}}})"));
  events.push_back(parseLine(R"({"seq":20,"type":"tool/result","time":1700000003750,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"c_mcp","content":[{"type":"text","text":"ok"}]}}})"));
  events.push_back(parseLine(R"({"seq":21,"type":"tool/result","time":1700000003800,"surfaceOp":"append","data":{"message":{"role":"tool","toolCallId":"c_pres","content":[{"type":"text","text":"ok"}]}}})"));
  events.push_back(parseLine(R"({"seq":22,"type":"assistant/message","time":1700000003900,"surfaceOp":"append","data":{"turn":2,"message":{"role":"assistant","content":[{"type":"text","text":"全部完成"}]}}})"));
  events.push_back(parseLine(R"({"seq":23,"type":"turn/end","time":1700000004000,"data":{"turn":2}})"));

  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.step_collapse_timing = "never";
  opts.step_display_mode = "verbose";
  opts.english = false;
  const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);

  const dsh::ui::ChatDisplayItem* comp_item = nullptr;
  const dsh::ui::ChatDisplayItem* ws_item = nullptr;
  const dsh::ui::ChatDisplayItem* fork_item = nullptr;
  const dsh::ui::ChatDisplayItem* patch_item = nullptr;
  const dsh::ui::ChatDisplayItem* mcp_item = nullptr;
  const dsh::ui::ChatDisplayItem* tail_turn2 = nullptr;

  for (const auto& it : view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::Compaction) comp_item = &it;
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall) {
      if (it.tool_name == L"web_search") ws_item = &it;
      else if (it.tool_name == L"subagent_fork") fork_item = &it;
      else if (it.tool_name == L"apply_patch") patch_item = &it;
      else if (it.tool_name == L"mcp__github__search_code") mcp_item = &it;
    }
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::TurnTail && it.turn == 2) tail_turn2 = &it;
  }

  CHECK(tail_turn2 != nullptr);
  if (tail_turn2) {
    CHECK(!tail_turn2->usage_breakdown.routes.empty());
    if (!tail_turn2->usage_breakdown.routes.empty()) {
      CHECK(tail_turn2->usage_breakdown.routes[0].provider == L"deepseek");
      CHECK(tail_turn2->usage_breakdown.routes[0].model == L"deepseek-reasoner");
    }
    CHECK(!tail_turn2->deliverables.empty() && tail_turn2->deliverables[0].filename == L"架构说明文档");
  }
  // W6：正常收到 turn/end 且正文已结束时即使有 trailing 工具也允许分叉；interrupted 结束轮禁用。
  CHECK(tail_turn2 != nullptr && tail_turn2->can_fork_turn);
  {
    std::vector<dsh::compat::SessionEvent> interrupted_events;
    interrupted_events.push_back(parseLine(
        R"({"seq":1,"type":"turn/start","time":1700000010000,"data":{"turn":1}})"));
    interrupted_events.push_back(parseLine(
        R"({"seq":2,"type":"user/message","time":1700000010100,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"x"}]}})"));
    interrupted_events.push_back(parseLine(
        R"({"seq":3,"type":"assistant/message","time":1700000010200,"surfaceOp":"append","data":{"turn":1,"message":{"role":"assistant","content":[{"type":"text","text":"partial"}]}}})"));
    interrupted_events.push_back(parseLine(
        R"({"seq":4,"type":"turn/end","time":1700000010300,"data":{"turn":1,"reason":{"kind":"interrupted"}}})"));
    const auto interrupted_view = dsh::ui::SessionViewProjector::projectEvents(interrupted_events, opts);
    const dsh::ui::ChatDisplayItem* interrupted_tail = nullptr;
    for (const auto& it : interrupted_view.items) {
      if (it.kind == dsh::ui::ChatDisplayItem::Kind::TurnTail && it.turn == 1) interrupted_tail = &it;
    }
    CHECK(interrupted_tail != nullptr && !interrupted_tail->can_fork_turn);
  }
  CHECK(comp_item != nullptr);
  if (comp_item) {
    CHECK(comp_item->shadowed_event_count == 4);  // seq 2, 5, 7, 8 按活跃位置切片精确遮蔽且保护 seq 0 system/message
    CHECK(comp_item->compaction_summary_utf8.find("Primary Request") != std::string::npos);
    CHECK(comp_item->compaction_summary_utf8.find("Next Step") != std::string::npos);
  }
  CHECK(ws_item != nullptr && ws_item->tool_summary == L"cpp20 coroutines, conpty win11");
  CHECK(fork_item != nullptr && fork_item->title == L"派生子智能体" && fork_item->tool_summary == L"auditor");
  CHECK(patch_item != nullptr && patch_item->tool_file_path == L"src/a.cpp" && patch_item->diff_added == 1);
  CHECK(mcp_item != nullptr && mcp_item->title == L"MCP · github" && mcp_item->tool_summary == L"search_code");
}

void testSubagentForkSeedAndSettledTrigger() {
  std::vector<dsh::compat::SessionEvent> fork_events;
  fork_events.push_back(parseLine(R"({"seq":1,"type":"subagent/catalog","time":1700000001000,"data":{"childId":"inherited-child","mode":"continuable","label":"Parent child"}})"));
  fork_events.push_back(parseLine(R"({"seq":2,"type":"session/end-seed","time":1700000002000,"data":{"inherited":true}})"));
  fork_events.push_back(parseLine(R"({"seq":3,"type":"subagent/catalog","time":1700000003000,"data":{"childId":"own-child","mode":"continuable","label":"Own child"}})"));
  dsh::ui::SessionViewProjector::Options fork_opts;
  fork_opts.session_id = "fork-session";
  const auto fork_view = dsh::ui::SessionViewProjector::projectEvents(fork_events, fork_opts);
  CHECK(fork_view.spawned_subagents.size() == 1);
  if (fork_view.spawned_subagents.size() == 1) {
    CHECK(fork_view.spawned_subagents[0].child_session_id == "own-child");
    CHECK(fork_view.spawned_subagents[0].mode == "continuable");
  }

  std::vector<dsh::compat::SessionEvent> settled_events;
  settled_events.push_back(parseLine(R"({"seq":1,"type":"turn/start","time":1700000001000,"data":{"turn":1}})"));
  settled_events.push_back(parseLine(R"({"seq":2,"type":"subagent/catalog","time":1700000001001,"data":{"childId":"child-42","mode":"continuable","label":"Worker"}})"));
  settled_events.push_back(parseLine(R"({"seq":3,"type":"user/message","time":1700000001002,"surfaceOp":"append","data":{"role":"user","source":{"kind":"subagent-settled","form":"notice","senderSessionId":"child-42","stopReason":"aborted","summary":"Stopped by user"},"content":[{"type":"text","text":"Subagent run aborted by user"}]}})"));
  dsh::ui::SessionViewProjector::Options settled_opts;
  settled_opts.english = false;
  const auto settled_view = dsh::ui::SessionViewProjector::projectEvents(settled_events, settled_opts);
  const dsh::ui::ChatDisplayItem* trig = nullptr;
  for (const auto& it : settled_view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::TurnTrigger) trig = &it;
  }
  CHECK(trig != nullptr);
  if (trig) {
    CHECK(trig->tool_name == L"subagent-settled");
    CHECK(trig->title == L"子智能体任务已停止");
    CHECK(trig->trigger_stop_reason == "aborted");
    CHECK(trig->trigger_sender_session_id == "child-42");
    CHECK(trig->body.find(L"Subagent run aborted by user") != std::wstring::npos);
  }
  CHECK(settled_view.spawned_subagents.size() == 1);
  if (settled_view.spawned_subagents.size() == 1) {
    CHECK(!settled_view.spawned_subagents[0].running);
    CHECK(!settled_view.spawned_subagents[0].last_turn_completed);
  }
  // 同一 settled 投影路径需覆盖非正常结束的其他 stopReason，不能让 refusal/max-tokens 显示完成。
  auto settled_title_for = [&](const char* reason, const char* body, std::wstring& title) {
    auto events = settled_events;
    events[2].data["source"]["stopReason"] = reason;
    events[2].data["content"][0]["text"] = body;
    const auto view = dsh::ui::SessionViewProjector::projectEvents(events, settled_opts);
    for (const auto& item : view.items) {
      if (item.kind == dsh::ui::ChatDisplayItem::Kind::TurnTrigger) {
        title = item.title;
        return;
      }
    }
  };
  std::wstring refusal_title;
  settled_title_for("refusal", "Subagent declined the task", refusal_title);
  CHECK(refusal_title == L"子智能体拒绝执行");
  std::wstring limit_title;
  settled_title_for("max-tokens", "Subagent reached the token limit", limit_title);
  CHECK(limit_title == L"子智能体已达 token 上限");
}

void testReadImageProjectionFacts() {
  // JSON 正文里的换行需要保留为 \\n 转义；raw string 中直接写反斜杠 n
  const std::string envelope = R"(<path>E:/ws/shots/panel.png</path>\n<type>image</type>\n<content>\nimage/png image, 800x600 px, 4096 bytes (downscaled from 1600x1200 px; multiply coordinates by 2.00 to locate features in the original file)\n</content>)";
  const std::string root_line =
      std::string(R"J({"seq":1,"type":"tool/call","time":1700000001000,"data":{"turn":1,"step":1,"callId":"call_img","name":"read_image","arguments":"{\"file_path\":\"shots/panel.png\"}"}})J")
      + "\n" + R"J({"seq":2,"type":"tool/result","time":1700000001100,"data":{"turn":1,"step":1,"meta":{"path":"E:/ws/shots/panel.png"},"message":{"role":"tool","toolCallId":"call_img","toolName":"read_image","content":[{"type":"text","text":")J" + envelope + R"J("},{"type":"image","attachment":{"attachmentId":"sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","mediaType":"image/png","bytes":4096,"width":800,"height":600,"originalDimensions":{"width":1600,"height":1200}}},{"type":"text","text":"hook note"}]}}})J";
  std::vector<dsh::compat::SessionEvent> events;
  {
    std::istringstream in(root_line);
    std::string one;
    while (std::getline(in, one)) {
      if (!one.empty()) events.push_back(parseLine(one));
    }
  }
  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.english = false;
  auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);
  const dsh::ui::ChatDisplayItem* item = nullptr;
  for (const auto& it : view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"read_image") item = &it;
  }
  CHECK(item != nullptr);
  if (item) {
    CHECK(item->tool_variant == dsh::ui::ToolVariant::Image);
    CHECK(item->tool_images.front().isValid());
    CHECK(item->tool_images.front().attachment_id == "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    CHECK(item->tool_images.front().path == "E:/ws/shots/panel.png");
    CHECK(item->tool_images.front().width == 800 && item->tool_images.front().height == 600);
    CHECK(item->tool_images.front().bytes == 4096);
    CHECK(item->tool_images.front().original_width == 1600 && item->tool_images.front().original_height == 1200);
    CHECK(item->tool_images.front().extra_text.find(L"hook note") != std::wstring::npos);
    CHECK(item->hasImageCard() && item->tool_images.size() == 1);
  }

  // 多图结果必须是完整、严格校验的图片信封；两者齐全才进入多图画廊，缺一即回退
  {
    dsh::compat::SessionEvent call_event;
    {
      std::istringstream in(root_line.substr(0, root_line.find('\n')));
      std::string one;
      if (std::getline(in, one)) call_event = parseLine(one);
    }
    const std::string second = R"J({"type":"image","attachment":{"attachmentId":"sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","mediaType":"image/webp","bytes":2048,"width":400,"height":300}})J";
    std::string multi_line = root_line;
    const std::string old_tail = R"J("hook note"}]}}})J";
    const size_t tail_pos = multi_line.rfind(old_tail);
    CHECK(tail_pos != std::string::npos);
    if (tail_pos != std::string::npos) {
      multi_line.replace(tail_pos, old_tail.size(), R"J("hook note"},)J" + second + R"J(]}}})J");
      std::istringstream in(multi_line);
      std::string one;
      dsh::compat::SessionEvent multi_event;
      while (std::getline(in, one)) if (!one.empty()) multi_event = parseLine(one);
      auto multi_view = dsh::ui::SessionViewProjector::projectEvents({call_event, multi_event}, opts);
      const dsh::ui::ChatDisplayItem* multi = nullptr;
      for (const auto& it : multi_view.items) {
        if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"read_image") multi = &it;
      }
      CHECK(multi != nullptr && multi->tool_images.size() == 2 && multi->hasImageCard());
      if (multi && multi->tool_images.size() == 2) {
        CHECK(multi->tool_images[1].media_type == "image/webp" && multi->tool_images[1].width == 400);
      }
    }
    std::string no_path = root_line;
    const std::string meta_text = R"("meta":{"path":"E:/ws/shots/panel.png"},)";
    const size_t meta_pos = no_path.find(meta_text);
    CHECK(meta_pos != std::string::npos);
    if (meta_pos != std::string::npos) {
      no_path.erase(meta_pos, meta_text.size());
      std::istringstream in(no_path);
      std::string one;
      dsh::compat::SessionEvent no_path_event;
      while (std::getline(in, one)) if (!one.empty()) no_path_event = parseLine(one);
      auto no_path_view = dsh::ui::SessionViewProjector::projectEvents({call_event, no_path_event}, opts);
      const dsh::ui::ChatDisplayItem* fallback = nullptr;
      for (const auto& it : no_path_view.items) {
        if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"read_image") fallback = &it;
      }
      CHECK(fallback != nullptr && !fallback->hasImageCard());
    }
    std::string malformed_text = root_line;
    const std::string valid_text_block = R"J({"type":"text","text":"hook note"})J";
    const size_t text_pos = malformed_text.rfind(valid_text_block);
    CHECK(text_pos != std::string::npos);
    if (text_pos != std::string::npos) {
      malformed_text.replace(text_pos, valid_text_block.size(), R"J({"type":"text"})J");
      std::istringstream in(malformed_text);
      std::string one;
      dsh::compat::SessionEvent bad_event;
      while (std::getline(in, one)) if (!one.empty()) bad_event = parseLine(one);
      auto bad_view = dsh::ui::SessionViewProjector::projectEvents({call_event, bad_event}, opts);
      const dsh::ui::ChatDisplayItem* bad = nullptr;
      for (const auto& it : bad_view.items) {
        if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"read_image") bad = &it;
      }
      CHECK(bad != nullptr && !bad->hasImageCard());
    }
  }

  // PTC 子调用同样从 tool/ptc-dispatch 的 image block 提取完整事实
  std::vector<dsh::compat::SessionEvent> ptc_events;
  const std::string run_code_call = R"({"seq":1,"type":"tool/call","time":1700000002000,"data":{"turn":1,"step":1,"callId":"call_code","name":"run_code","arguments":"{\"code\":\"inspect(await tools.read_image({file_path: \\\"panel.png\\\"}))\"}"}})";
  const std::string dispatch_start = R"({"seq":2,"type":"tool/ptc-dispatch-start","time":1700000002100,"data":{"rootCallId":"call_code","parentCallId":"call_code","subCallId":"call_code:ptc:1","name":"read_image","arguments":{"file_path":"E:/ws/panel.png"}}})";
  const std::string dispatch =
      R"J({"seq":3,"type":"tool/ptc-dispatch","time":1700000002200,"data":{"rootCallId":"call_code","parentCallId":"call_code","subCallId":"call_code:ptc:1","name":"read_image","arguments":{"file_path":"E:/ws/panel.png"},"meta":{"path":"E:/ws/panel.png"},"isError":false,"content":[{"type":"text","text":")J" + envelope + R"J("},{"type":"image","attachment":{"attachmentId":"sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","mediaType":"image/png","bytes":4096,"width":800,"height":600,"originalDimensions":{"width":1600,"height":1200}}}]}})J";
  const std::string run_result = R"J({"seq":4,"type":"tool/result","time":1700000002300,"data":{"turn":1,"step":1,"message":{"role":"tool","toolCallId":"call_code","toolName":"run_code","content":[{"type":"text","text":"(inspected 1 image)"}]}}})J";
  {
    std::istringstream in(run_code_call + "\n" + dispatch_start + "\n" + dispatch + "\n" + run_result);
    std::string one;
    while (std::getline(in, one)) if (!one.empty()) ptc_events.push_back(parseLine(one));
  }
  auto ptc_view = dsh::ui::SessionViewProjector::projectEvents(ptc_events, opts);
  const dsh::ui::ChatDisplayItem* run_item = nullptr;
  for (const auto& it : ptc_view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"run_code") run_item = &it;
  }
  CHECK(run_item != nullptr && !run_item->sub_calls.empty());
  if (run_item && !run_item->sub_calls.empty()) {
    const auto& sc = run_item->sub_calls[0];
    CHECK(sc.tool_images.front().isValid());
    CHECK(sc.tool_images.front().width == 800 && sc.tool_images.front().height == 600 && sc.tool_images.front().bytes == 4096);
    CHECK(sc.tool_images.front().original_width == 1600 && sc.tool_images.front().original_height == 1200);
    CHECK(sc.tool_images.front().path == "E:/ws/panel.png");
  }
}

void testShellTerminalCardVariants() {
  const std::string omitted_args = R"({"command":"echo hi"})";
  const std::string described_args = R"({"description":"check output","command":"echo hi"})";
  const std::string foreground_meta = R"({"kind":"foreground","cwd":"E:/ws","exitCode":0})";
  const std::string foreground_no_cwd_meta = R"({"kind":"foreground","exitCode":0})";
  const std::string promoted_meta = R"({"kind":"promoted","jobId":"job_1","cwd":"E:/ws"})";
  const std::string persistent_meta = R"({"kind":"persistent","cwd":"E:/ws"})";

  // 省略 description 的 pwsh：结果记录了绝对 cwd 的一次性调用保留终端卡片，并读取退出码
  const auto pwsh_omitted_fg = projectShellCard("pwsh", omitted_args, foreground_meta);
  CHECK(pwsh_omitted_fg.tool_variant == dsh::ui::ToolVariant::Bash);
  CHECK(pwsh_omitted_fg.has_exit_code);
  CHECK(pwsh_omitted_fg.exit_code == 0);

  // 省略 description 的 pwsh：结果未记录 cwd，不能确认是一次性调用，走通用卡片
  const auto pwsh_omitted_no_cwd = projectShellCard("pwsh", omitted_args, foreground_no_cwd_meta);
  CHECK(pwsh_omitted_no_cwd.tool_variant == dsh::ui::ToolVariant::Generic);

  // 省略 description 的 pwsh：持久 Shell 即使记录 cwd 也走通用卡片
  const auto pwsh_omitted_persistent = projectShellCard("pwsh", omitted_args, persistent_meta);
  CHECK(pwsh_omitted_persistent.tool_variant == dsh::ui::ToolVariant::Generic);

  // 省略 description 的 bash：结果记录了绝对 cwd 仍保留终端卡片
  const auto bash_omitted_fg = projectShellCard("bash", omitted_args, foreground_meta);
  CHECK(bash_omitted_fg.tool_variant == dsh::ui::ToolVariant::Bash);
  CHECK(bash_omitted_fg.has_exit_code);
  CHECK(bash_omitted_fg.exit_code == 0);

  // 带 description 的 bash/pwsh 前台调用仍为终端卡片
  const auto bash_described_fg = projectShellCard("bash", described_args, foreground_meta);
  CHECK(bash_described_fg.tool_variant == dsh::ui::ToolVariant::Bash);
  const auto pwsh_described_fg = projectShellCard("pwsh", described_args, foreground_meta);
  CHECK(pwsh_described_fg.tool_variant == dsh::ui::ToolVariant::Bash);

  // 非 promoted 的后台与取消结果保持终端卡片
  const auto bash_described_cancelled =
      projectShellCard("bash", described_args, R"({"kind":"cancelled","cwd":"E:/ws"})");
  CHECK(bash_described_cancelled.tool_variant == dsh::ui::ToolVariant::Bash);
  const auto pwsh_described_background =
      projectShellCard("pwsh", described_args, R"({"kind":"background","jobId":"job_1","cwd":"E:/ws"})");
  CHECK(pwsh_described_background.tool_variant == dsh::ui::ToolVariant::Bash);

  // 超时转后台的 promoted 结果无退出状态，bash/pwsh、有无 description 都走通用卡片
  auto check_promoted_generic = [&](const dsh::ui::ChatDisplayItem& item) {
    CHECK(item.tool_variant == dsh::ui::ToolVariant::Generic);
    CHECK(!item.has_exit_code);
    CHECK(!item.null_exit_code);
  };
  check_promoted_generic(projectShellCard("bash", described_args, promoted_meta));
  check_promoted_generic(projectShellCard("pwsh", described_args, promoted_meta));
  check_promoted_generic(projectShellCard("bash", omitted_args, promoted_meta));
  check_promoted_generic(projectShellCard("pwsh", omitted_args, promoted_meta));

  // 历史会话的转后台结果 meta 只有 cwd，输出末行标记同样转为通用卡片且不推断退出码
  const auto bash_cwd_marker = projectShellCard(
      "bash", described_args, R"({"cwd":"E:/ws"})",
      "partial output\n[still running after 1000ms; moved to background job bash-7]");
  check_promoted_generic(bash_cwd_marker);
  // 标记后还有换行时不算末行标记；有 cwd 的省略 description pwsh 仍按终端卡
  const auto pwsh_cwd_marker_with_newline = projectShellCard(
      "pwsh", omitted_args, R"({"cwd":"E:/ws"})",
      "partial output\n[still running after 1000ms; moved to background job pwsh-3]\n");
  CHECK(pwsh_cwd_marker_with_newline.tool_variant == dsh::ui::ToolVariant::Bash);
  // 结果没有 meta 时末行标记仍生效
  const auto no_meta_marker = projectShellCard(
      "pwsh", described_args, "",
      "partial output\n[still running after 1000ms; moved to background job pwsh-4]");
  check_promoted_generic(no_meta_marker);
  // 标记必须位于输出末行
  const auto marker_not_last = projectShellCard(
      "bash", described_args, R"({"cwd":"E:/ws"})",
      "partial output\n[still running after 1000ms; moved to background job bash-7]\nmore output");
  CHECK(marker_not_last.tool_variant == dsh::ui::ToolVariant::Bash);
  // 省略 description 且结果没有 meta 时也按通用卡片处理
  const auto pwsh_omitted_no_meta = projectShellCard("pwsh", omitted_args, "");
  CHECK(pwsh_omitted_no_meta.tool_variant == dsh::ui::ToolVariant::Generic);

  // 其他 Shell 别名省略 description 时仍不按一次性终端卡片处理
  const auto run_shell_omitted = projectShellCard("run_shell", omitted_args, foreground_meta);
  CHECK(run_shell_omitted.tool_variant == dsh::ui::ToolVariant::Generic);
}

void testPtcShellSubCallVariants() {
  const std::string omitted_args = R"({"command":"echo hi"})";
  const std::string described_args = R"({"description":"check output","command":"echo hi"})";
  const std::string foreground_meta = R"({"kind":"foreground","cwd":"E:/ws","exitCode":0})";
  const std::string promoted_meta = R"({"kind":"promoted","jobId":"job_1","cwd":"E:/ws"})";

  // 正常嵌套 bash/pwsh 有 description + 前台结果仍绘制终端卡
  const auto bash_fg = projectPtcShellSubCall("bash", described_args, foreground_meta, "hi\n[exit code: 0]");
  CHECK(bash_fg.variant == dsh::ui::ToolVariant::Bash);
  const auto pwsh_fg = projectPtcShellSubCall("pwsh", described_args, foreground_meta, "hi");
  CHECK(pwsh_fg.variant == dsh::ui::ToolVariant::Bash);

  // promoted meta 与仅有 cwd 的末行标记结果均转为通用卡片
  const auto bash_promoted = projectPtcShellSubCall("bash", described_args, promoted_meta, "partial output");
  CHECK(bash_promoted.variant == dsh::ui::ToolVariant::Generic);
  const auto pwsh_promoted = projectPtcShellSubCall("pwsh", omitted_args, promoted_meta, "partial output");
  CHECK(pwsh_promoted.variant == dsh::ui::ToolVariant::Generic);
  const auto bash_marker = projectPtcShellSubCall(
      "bash", described_args, R"({"cwd":"E:/ws"})",
      "partial output\n[still running after 1000ms; moved to background job bash-7]");
  CHECK(bash_marker.variant == dsh::ui::ToolVariant::Generic);
  const auto pwsh_marker_newline = projectPtcShellSubCall(
      "pwsh", described_args, R"({"cwd":"E:/ws"})",
      "partial output\n[still running after 1000ms; moved to background job pwsh-3]\n");
  CHECK(pwsh_marker_newline.variant == dsh::ui::ToolVariant::Bash);
  const auto no_meta_marker = projectPtcShellSubCall(
      "pwsh", omitted_args, "",
      "partial output\n[still running after 1000ms; moved to background job pwsh-4]");
  CHECK(no_meta_marker.variant == dsh::ui::ToolVariant::Generic);

  // 省略 description：结果记录绝对 cwd 且非 persistent 的 bash/pwsh 保持终端卡片
  const auto bash_omitted = projectPtcShellSubCall("bash", omitted_args, foreground_meta, "hi");
  CHECK(bash_omitted.variant == dsh::ui::ToolVariant::Bash);
  const auto pwsh_omitted = projectPtcShellSubCall("pwsh", omitted_args, foreground_meta, "hi");
  CHECK(pwsh_omitted.variant == dsh::ui::ToolVariant::Bash);
  const auto bash_omitted_no_cwd = projectPtcShellSubCall(
      "bash", omitted_args, R"({"kind":"foreground","exitCode":0})", "hi");
  CHECK(bash_omitted_no_cwd.variant == dsh::ui::ToolVariant::Generic);
  const auto pwsh_omitted_persistent = projectPtcShellSubCall(
      "pwsh", omitted_args, R"({"kind":"persistent","cwd":"E:/ws"})", "hi");
  CHECK(pwsh_omitted_persistent.variant == dsh::ui::ToolVariant::Generic);
  // description 必须是非空白字符串，参数解析失败同样走通用卡片
  const auto bash_blank_desc = projectPtcShellSubCall(
      "bash", R"({"description":"  ","command":"echo hi"})", foreground_meta, "hi");
  CHECK(bash_blank_desc.variant == dsh::ui::ToolVariant::Generic);
  const auto bash_bad_args = projectPtcShellSubCall("bash", R"("not-json")", foreground_meta, "hi");
  CHECK(bash_bad_args.variant == dsh::ui::ToolVariant::Generic);
}

void testShellStatuslessExitAndBackgroundContracts() {
  using namespace dsh::ui;
  const std::string described_args = R"({"description":"check output","command":"echo hi"})";
  const std::string omitted_args = R"({"command":"echo hi"})";
  const std::string cwd_meta = R"({"cwd":"E:/ws"})";
  const std::string bg_args = R"({"description":"check output","command":"echo hi","run_in_background":true})";
  const std::string bg_omitted_args = R"({"command":"echo hi","run_in_background":true})";
  const std::string promoted_meta = R"({"kind":"promoted","jobId":"job_1","cwd":"E:/ws"})";
  const std::string promoted_tail = "partial output\n[still running after 1000ms; moved to background job bash-7]";

  // 主动后台调用（args 或 meta 的 background 事实）带 promoted 文本/meta 时保留后台终端状态
  const auto bg_promoted_text = projectShellCard("bash", bg_args, cwd_meta, promoted_tail);
  CHECK(bg_promoted_text.tool_variant == ToolVariant::Bash);
  CHECK(bg_promoted_text.run_in_background);
  CHECK(!bg_promoted_text.has_exit_code && !bg_promoted_text.null_exit_code);
  const auto bg_promoted_meta = projectShellCard("pwsh", bg_omitted_args, promoted_meta, "partial output");
  CHECK(bg_promoted_meta.tool_variant == ToolVariant::Bash);
  CHECK(bg_promoted_meta.run_in_background);
  const auto bg_meta_flag = projectShellCard("bash", described_args, R"({"background":true,"cwd":"E:/ws"})", promoted_tail);
  CHECK(bg_meta_flag.tool_variant == ToolVariant::Bash);
  CHECK(bg_meta_flag.run_in_background);

  // isError 先于退出码/后台：即使 meta 带 exitCode、输出带标记也走通用卡且不解析退出状态
  const auto errored = projectShellCard("bash", bg_args,
                                        R"({"kind":"foreground","cwd":"E:/ws","exitCode":7})",
                                        "boom\n[exit code: 7]", true);
  CHECK(errored.tool_variant == ToolVariant::Generic);
  CHECK(errored.is_error);
  CHECK(!errored.has_exit_code && !errored.null_exit_code && errored.exit_signal.empty());

  // 上游 rc.5 spill notice：完整结构在末尾时 statusless，且不从预览正文推断退出码
  const std::string up_notice =
      R"((Omitted 50000 bytes. Full formatted result stored at: /spill/output.txt. Read the file.))";
  const auto up = projectShellCard("bash", described_args, cwd_meta, "output\n[exit code: 9]\n\n" + up_notice);
  CHECK(up.tool_variant == ToolVariant::Generic);
  CHECK(!up.has_exit_code && !up.null_exit_code);
  const auto up_mid = projectShellCard("bash", described_args, cwd_meta, "preview\n\n" + up_notice + "\nmore output");
  CHECK(up_mid.tool_variant == ToolVariant::Bash);
  CHECK(hasUpstreamSpillNotice(up_notice));
  CHECK(hasUpstreamSpillNotice("preview\n\n" + up_notice));
  CHECK(hasUpstreamSpillNotice(R"((More bytes were omitted. Full formatted result stored at: /spill/out.txt. Read it.))"));
  CHECK(hasUpstreamSpillNotice(
      "(Omitted 12 bytes. Omitted 2 images. Full formatted result stored at: /spill/报告 (1).txt. Read it.\n\n(additional guidance))"));
  CHECK(!hasUpstreamSpillNotice(
      R"((Omitted 0042 bytes. Full formatted result stored at: /spill/out.txt. Read it.))"));
  CHECK(!hasUpstreamSpillNotice(
      R"((Omitted -1 bytes. Full formatted result stored at: /spill/out.txt. Read it.))"));
  CHECK(!hasUpstreamSpillNotice(
      R"((Ignored 42 bytes. Full formatted result stored at: /spill/out.txt. Read it.))"));
  CHECK(!hasUpstreamSpillNotice(R"((Omitted 42 bytes. Full formatted result stored at: /spill/out.txt))"));
  CHECK(!hasUpstreamSpillNotice("\n\n(ordinary output)"));

  // DSH-N 自身 applySpillPolicy 结构：无 tail、带 Tail preview、spill 写入失败、shell 输出截断提示
  const std::string native_notice =
      "\n\n...[Output spilled to disk: /tmp/spill.txt (total 100 bytes, 50 characters omitted). "
      "Use \x60read\x60 with \x60offset\x60 and \x60limit\x60 to inspect full output.]";
  const auto native_no_tail = projectShellCard("pwsh", described_args, cwd_meta, "HEAD" + native_notice + "\n");
  CHECK(native_no_tail.tool_variant == ToolVariant::Generic);
  const auto native_tail = projectShellCard(
      "pwsh", described_args, cwd_meta, "HEAD" + native_notice + "\n\n--- Tail preview ---\ntail\n[exit code: 9]");
  CHECK(native_tail.tool_variant == ToolVariant::Generic);
  CHECK(!native_tail.has_exit_code && !native_tail.null_exit_code);
  const auto native_bad_suffix = projectShellCard(
      "bash", described_args, cwd_meta, "HEAD" + native_notice + "\n\n--- Preview ---\nactual");
  CHECK(native_bad_suffix.tool_variant == ToolVariant::Bash);
  CHECK(hasNativeSpillNotice("HEAD" + native_notice + "\n"));
  CHECK(hasNativeSpillNotice("HEAD" + native_notice + "\n\n--- Tail preview ---\nany tail"));
  CHECK(hasNativeSpillNotice(native_notice.substr(2)));
  CHECK(!hasNativeSpillNotice("HEAD" + native_notice.substr(2)));
  CHECK(!hasNativeSpillNotice("HEAD" + native_notice + "\nmore"));
  CHECK(!hasNativeSpillNotice("HEAD" + native_notice + "\n\n--- Tail preview ---"));
  const auto spill_failed =
      projectShellCard("bash", described_args, cwd_meta, "partial\n...[output truncated; spill write failed]");
  CHECK(spill_failed.tool_variant == ToolVariant::Generic);
  CHECK(projectShellCard("bash", described_args, cwd_meta, "ok...[output truncated; spill write failed]").tool_variant ==
        ToolVariant::Bash);
  CHECK(projectShellCard("bash", described_args, cwd_meta, "...[output truncated; spill write failed]").tool_variant ==
        ToolVariant::Bash);
  CHECK(!hasNativeSpillWriteFailed("ok...[output truncated; spill write failed]"));
  CHECK(!hasNativeSpillWriteFailed("...[output truncated; spill write failed]"));
  CHECK(hasNativeSpillWriteFailed("ok\n...[output truncated; spill write failed]"));
  CHECK(projectShellCard("bash", described_args, cwd_meta, "partial\n[output truncated]").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", described_args, cwd_meta,
                         "partial\n[output truncated; full output: C:/tmp/out.log]").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", described_args, cwd_meta,
                         "partial\n[output truncated; spilled first 64 MiB (truncated) to: C:/tmp/out.log]").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", described_args, cwd_meta, "echo '[output truncated]'").tool_variant ==
        ToolVariant::Bash);
  CHECK(projectShellCard("bash", described_args, cwd_meta, "[output truncated; full output: C:/tmp/out.log]").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", described_args, cwd_meta, "literal[output truncated]").tool_variant ==
        ToolVariant::Bash);

  // 退出码只按完整原始 output 末尾解析：>64KB 预览里的伪标记不得生效，真实尾标记仍须读出
  const std::string big_with_tail = "x\n[exit code: 5]\n" + std::string(70000, 'a') + "\n[exit code: 7]";
  const auto big = projectShellCard("bash", described_args, cwd_meta, big_with_tail);
  CHECK(big.tool_variant == ToolVariant::Bash);
  CHECK(big.tool_output_utf8.size() <= 65536);
  CHECK(big.has_exit_code && big.exit_code == 7);
  const std::string big_only_preview_marker = "x\n[exit code: 5]\n" + std::string(70000, 'a');
  const auto big2 = projectShellCard("bash", described_args, cwd_meta, big_only_preview_marker);
  CHECK(big2.tool_variant == ToolVariant::Bash);
  CHECK(!big2.has_exit_code && !big2.null_exit_code);
  const auto exit_mid = projectShellCard("bash", described_args, cwd_meta, "[exit code: 4]\nhi");
  CHECK(!exit_mid.has_exit_code && !exit_mid.null_exit_code);
  const auto exit_trail_nl = projectShellCard("bash", described_args, cwd_meta, "hi\n[exit code: 5]\n");
  CHECK(!exit_trail_nl.has_exit_code && !exit_trail_nl.null_exit_code);
  const auto exit_null = projectShellCard("bash", described_args, cwd_meta, "hi\n[exit code: null]");
  CHECK(exit_null.null_exit_code && !exit_null.has_exit_code);
  const auto exit_signal = projectShellCard("bash", described_args, cwd_meta, "hi\n[killed by signal: SIGTERM]");
  CHECK(exit_signal.exit_signal == L"SIGTERM");
  CHECK(!exit_signal.has_exit_code);

  // 32KB 参数预览截断后不得重解析 downgrade：投影阶段用完整参数判出的 Bash 保留
  const std::string huge_args =
      R"({"description":"check","command":"echo hi","padding":")" + std::string(40000, 'x') + R"("})";
  const auto truncated = projectShellCard("bash", huge_args, cwd_meta, "ok");
  CHECK(truncated.tool_variant == ToolVariant::Bash);
  CHECK(!truncated.tool_args_complete);
  CHECK(truncated.tool_args_utf8.size() <= 32768);
  // 完整但畸形/非对象的参数仍是无效参数，执行结果落地后保持通用卡
  const auto malformed = projectShellCard("bash", "not-json", cwd_meta, "ok");
  CHECK(malformed.tool_variant == ToolVariant::Generic);
  CHECK(malformed.tool_args_complete);
  const auto non_object = projectShellCard("bash", R"([1,2,3])", cwd_meta, "ok");
  CHECK(non_object.tool_variant == ToolVariant::Generic);

  // 截断 args 的结算：仅当 populate 已判 Bash、且按完整 args 得到的 description/cwd 事实满足才保留
  const std::string huge_padding = std::string(40000, 'x');
  const std::string huge_bad_desc =
      R"({"description":7,"command":"echo hi","padding":")" + huge_padding + R"("})";
  const auto trunc_bad_desc = projectShellCard("bash", huge_bad_desc, R"({"cwd":"E:/ws","exitCode":0})", "out");
  CHECK(trunc_bad_desc.tool_variant == ToolVariant::Generic);
  CHECK(!trunc_bad_desc.tool_args_complete);
  const std::string huge_omitted = R"({"command":"echo hi","padding":")" + huge_padding + R"("})";
  const auto trunc_omitted_no_cwd = projectShellCard("bash", huge_omitted, R"({"exitCode":0})", "out");
  CHECK(trunc_omitted_no_cwd.tool_variant == ToolVariant::Generic);
  CHECK(!trunc_omitted_no_cwd.tool_args_complete);
  const auto trunc_omitted_rel_cwd = projectShellCard("bash", huge_omitted, R"({"cwd":"ws","exitCode":0})", "out");
  CHECK(trunc_omitted_rel_cwd.tool_variant == ToolVariant::Generic);
  const auto trunc_omitted_cwd = projectShellCard("bash", huge_omitted, cwd_meta, "out");
  CHECK(trunc_omitted_cwd.tool_variant == ToolVariant::Bash);
  const auto trunc_legacy_omitted = projectShellCard("powershell", huge_omitted, cwd_meta, "out");
  CHECK(trunc_legacy_omitted.tool_variant == ToolVariant::Generic);
  const std::string huge_described =
      R"({"description":"check","command":"echo hi","padding":")" + huge_padding + R"("})";
  const auto trunc_legacy_described = projectShellCard("run_shell", huge_described, cwd_meta, "out");
  CHECK(trunc_legacy_described.tool_variant == ToolVariant::Bash);

  // 同一 callId 的第二次 tool/result（上下文剪枝 SurfaceReplace）：不得因首次 attach 已降级而丢失初始 Bash 事实
  {
    using nlohmann::json;
    const std::string call_id = "call_pruned_shell";
    const json call_event = {{"seq", 1},
                             {"type", "tool/call"},
                             {"time", 1700000001000},
                             {"data",
                              {{"turn", 1},
                               {"step", 1},
                               {"callId", call_id},
                               {"name", "bash"},
                               {"arguments", huge_described}}}};
    auto make_result = [&](uint64_t seq, const std::string& text) {
      return json{{"seq", seq},
                  {"type", "tool/result"},
                  {"time", 1700000001000 + seq},
                  {"data",
                   {{"turn", 1},
                    {"step", 1},
                    {"message",
                     {{"role", "tool"},
                      {"toolCallId", call_id},
                      {"toolName", "bash"},
                      {"content", json::array({{{"type", "text"}, {"text", text}}})}}},
                    {"meta", {{"kind", "foreground"}, {"cwd", "E:/ws"}, {"exitCode", 0}}}}}};
    };
    // 第一次结果带 DSH-N spill 结构 → 截断 args 路径下 previous_terminal=true 但 statusless 降为 Generic
    const std::string spilled_text = "HEAD" + native_notice + "\n\n--- Tail preview ---\nTAIL";
    const std::string pruned_text = "HEAD\n\n[... tool result middle pruned ...]\n\nTAIL";
    std::vector<dsh::compat::SessionEvent> events;
    events.push_back(parseLine(call_event.dump()));
    events.push_back(parseLine(make_result(2, spilled_text).dump()));
    auto replaced = parseLine(make_result(3, pruned_text).dump());
    replaced.surface_op = dsh::compat::SurfaceReplace{2, 2};
    events.push_back(std::move(replaced));
    dsh::ui::SessionViewProjector::Options opts;
    opts.workspace_utf8 = "E:/ws";
    opts.english = false;
    const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);
    const ChatDisplayItem* pruned_item = nullptr;
    for (const auto& it : view.items) {
      if (it.kind == ChatDisplayItem::Kind::ToolCall && it.tool_name == L"bash") pruned_item = &it;
    }
    CHECK(pruned_item != nullptr);
    if (pruned_item) {
      CHECK(!pruned_item->tool_args_complete);
      CHECK(pruned_item->shell_started_terminal);
      CHECK(pruned_item->tool_output_utf8.find("tool result middle pruned") != std::string::npos);
      CHECK(pruned_item->tool_variant == ToolVariant::Bash);
      CHECK(pruned_item->has_exit_code && pruned_item->exit_code == 0);
    }
  }

  // 描述空白按 JS trim（含 U+3000/NBSP/LS/PS/FEFF），零宽空格 U+200B 不是空白
  const std::string u_blank =
      R"({"description":"\u3000\u00a0\u2028\u2029\ufeff\u2000\u200a\u205f\t \n","command":"echo hi"})";
  CHECK(projectShellCard("bash", u_blank, cwd_meta, "ok").tool_variant == ToolVariant::Generic);
  CHECK(projectPtcShellSubCall("pwsh", u_blank, cwd_meta, "ok").variant == ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"description":"\u200b","command":"echo hi"})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Bash);
  CHECK(projectShellCard("bash", R"({"description":"\u3000Run echo\u3000","command":"echo hi"})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Bash);

  // 共享参数合法性：command/timeoutMs/workdir/run_in_background 与 DSH-N 别名归一化
  CHECK(projectShellCard("bash", R"({"description":"x"})", cwd_meta, "ok").tool_variant == ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"\u3000\u00a0"})", cwd_meta, "ok").tool_variant == ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","timeoutMs":0})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","timeoutMs":-1})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","timeoutMs":"5"})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","timeoutMs":1.5})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Bash);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","run_in_background":"yes"})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","workdir":7})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","cwd":"E:/ws","timeout":1.5})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Bash);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","timeout":0})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Generic);
  CHECK(projectShellCard("bash", R"({"command":"echo hi","cwd":7})", cwd_meta, "ok").tool_variant ==
        ToolVariant::Generic);

  // PTC 子调用：后台标志、isError 优先、spill 通用化、运行中省略 description 仍保留 Bash
  const auto ptc_bg = projectPtcShellSubCall(
      "bash", bg_args, R"({"kind":"background","jobId":"job_1","cwd":"E:/ws"})", "Started background job \x60job_1\x60");
  CHECK(ptc_bg.variant == ToolVariant::Bash);
  CHECK(ptc_bg.background && !ptc_bg.running);
  const auto ptc_bg_meta = projectPtcShellSubCall("pwsh", omitted_args, R"({"background":true})", "ack");
  CHECK(ptc_bg_meta.variant == ToolVariant::Bash);
  CHECK(ptc_bg_meta.background);
  const auto ptc_bg_promoted = projectPtcShellSubCall("bash", bg_args, promoted_meta, promoted_tail);
  CHECK(ptc_bg_promoted.variant == ToolVariant::Bash);
  CHECK(ptc_bg_promoted.background);
  const auto ptc_err = projectPtcShellSubCall("bash", described_args, cwd_meta, "boom\n[exit code: 7]", true);
  CHECK(ptc_err.variant == ToolVariant::Generic);
  CHECK(ptc_err.is_error && !ptc_err.background);
  const auto ptc_err_bg = projectPtcShellSubCall("bash", bg_args, cwd_meta, "boom", true);
  CHECK(ptc_err_bg.variant == ToolVariant::Generic);
  CHECK(ptc_err_bg.is_error && ptc_err_bg.background);
  CHECK(projectPtcShellSubCall("pwsh", described_args, cwd_meta, "out\n\n" + up_notice).variant == ToolVariant::Generic);
  CHECK(projectPtcShellSubCall("bash", described_args, cwd_meta, "HEAD" + native_notice + "\n").variant ==
        ToolVariant::Generic);
  const auto ptc_running = projectPtcRunningShellSubCall("pwsh", omitted_args);
  CHECK(ptc_running.variant == ToolVariant::Bash);
  CHECK(ptc_running.running && !ptc_running.background);
  const auto ptc_running_invalid = projectPtcRunningShellSubCall("bash", R"({"description":"x"})");
  CHECK(ptc_running_invalid.variant == ToolVariant::Generic);
  CHECK(ptc_running_invalid.running);
  const auto ptc_running_bg = projectPtcRunningShellSubCall("bash", bg_args);
  CHECK(ptc_running_bg.variant == ToolVariant::Bash);
  CHECK(ptc_running_bg.running && ptc_running_bg.background);
  const auto ptc_running_omitted = projectPtcRunningShellSubCall("bash", omitted_args);
  CHECK(ptc_running_omitted.variant == ToolVariant::Bash && ptc_running_omitted.running);
}

void testDurablePrunerProjectionRegression() {
  using nlohmann::json;
  const std::string call_id = "call_prune_durable";
  const json call_event = {{"seq", 1},
                           {"type", "tool/call"},
                           {"time", 1700000001000},
                           {"data",
                            {{"turn", 1},
                             {"step", 1},
                             {"callId", call_id},
                             {"name", "bash"},
                             {"arguments", R"({"command":"echo durable"})"}}}};
  auto make_result = [&](uint64_t seq, const std::string& text) {
    return json{{"seq", seq},
                {"type", "tool/result"},
                {"time", 1700000001000 + seq},
                {"data",
                 {{"turn", 1},
                  {"step", 1},
                  {"message",
                   {{"role", "tool"},
                    {"toolCallId", call_id},
                    {"toolName", "bash"},
                    {"content", json::array({{{"type", "text"}, {"text", text}}})}}},
                  {"meta", {{"kind", "foreground"}, {"cwd", "E:/ws"}, {"exitCode", 0}}}}}};
  };
  const std::string long_text = "HEAD" + std::string(200, 'x') + "TAIL";
  std::vector<dsh::compat::SessionEvent> events;
  events.push_back(parseLine(call_event.dump()));
  events.push_back(parseLine(make_result(2, long_text).dump()));
  dsh::agent::ContextGovConfig cfg;
  cfg.retain_recent_tokens = 20000;
  cfg.prune_threshold_chars = 80;
  cfg.prune_head_chars = 20;
  cfg.prune_tail_chars = 10;
  auto prunes = dsh::agent::buildToolResultPruneEvents(events, 3, 1700000003000, cfg);
  CHECK(prunes.size() == 2);
  if (prunes.size() == 2) {
    CHECK(prunes[0].type == "compaction/prune" && prunes[1].type == "tool/result");
    CHECK(prunes[1].seq == prunes[0].seq + 1);
    CHECK(std::holds_alternative<dsh::compat::SurfaceReplace>(prunes[1].surface_op));
    if (std::holds_alternative<dsh::compat::SurfaceReplace>(prunes[1].surface_op)) {
      const auto& span = std::get<dsh::compat::SurfaceReplace>(prunes[1].surface_op);
      CHECK(span.start_seq == 2 && span.end_seq == 2);
    }
    events.push_back(prunes[0]);
    events.push_back(std::move(prunes[1]));
  }
  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.english = false;
  const auto view = dsh::ui::SessionViewProjector::projectEvents(events, opts);
  const dsh::ui::ChatDisplayItem* pruned_item = nullptr;
  int matching_cards = 0;
  for (const auto& it : view.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"bash" &&
        it.call_id == call_id) {
      ++matching_cards;
      pruned_item = &it;
    }
  }
  CHECK(matching_cards == 1);
  CHECK(pruned_item != nullptr);
  if (pruned_item) {
    CHECK(pruned_item->tool_variant == dsh::ui::ToolVariant::Bash);
    CHECK(pruned_item->call_id == call_id);
    const std::string marker = "[... tool result middle pruned ...]";
    CHECK(pruned_item->tool_output_utf8.find(marker) != std::string::npos);
    CHECK(pruned_item->tool_output_utf8.find(marker) == pruned_item->tool_output_utf8.rfind(marker));
    CHECK(pruned_item->has_exit_code && pruned_item->exit_code == 0);
  }
}

void testStickyTurnAndRequestHeaderFlags() {
  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.english = false;
  const auto turn_start = parseLine(R"({"seq":0,"type":"turn/start","time":1700000001000,"data":{"turn":1}})");
  const auto req_header = parseLine(R"({"seq":1,"type":"request/header","time":1700000001100,"data":{"header":{"config":{"provider":"deepseek","model":"deepseek-chat"},"tools":[]}}})");

  // 全量投影：turn/start 与 request/header 分别置位，互不误置
  const auto empty_view = dsh::ui::SessionViewProjector::projectEvents({}, opts);
  CHECK(!empty_view.has_turn_start && !empty_view.has_request_header);
  const auto start_only = dsh::ui::SessionViewProjector::projectEvents({turn_start}, opts);
  CHECK(start_only.has_turn_start && !start_only.has_request_header);
  const auto header_only = dsh::ui::SessionViewProjector::projectEvents({req_header}, opts);
  CHECK(!header_only.has_turn_start && header_only.has_request_header);
  const auto both = dsh::ui::SessionViewProjector::projectEvents({turn_start, req_header}, opts);
  CHECK(both.has_turn_start && both.has_request_header);

  // 索引摘要 + 尾窗合并：request/header 仅在前序轮次时仍保留置位，不被尾窗投影清零
  const auto tmp_dir = std::filesystem::temp_directory_path() / "dsh_projector_sticky_flags_test";
  std::error_code rm_ec;
  std::filesystem::remove_all(tmp_dir, rm_ec);
  {
    dsh::compat::SessionStore store(tmp_dir);
    dsh::compat::SessionHeader header;
    header.id = "projector-sticky-flags";
    header.cwd = "E:/ws";
    header.created_at_ms = 1000;
    std::vector<dsh::compat::SessionEvent> events;
    events.push_back(turn_start);
    events.push_back(parseLine(R"({"seq":1,"type":"request/header","time":1700000001100,"data":{"header":{"config":{"provider":"deepseek","model":"deepseek-chat"},"tools":[]}}})"));
    events.push_back(parseLine(R"({"seq":2,"type":"user/message","time":1700000001200,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"first"}]}})"));
    events.push_back(parseLine(R"({"seq":3,"type":"turn/end","time":1700000001300,"data":{"turn":1}})"));
    events.push_back(parseLine(R"({"seq":4,"type":"turn/start","time":1700000010000,"data":{"turn":2}})"));
    events.push_back(parseLine(R"({"seq":5,"type":"user/message","time":1700000010100,"surfaceOp":"append","data":{"role":"user","content":[{"type":"text","text":"second"}]}})"));
    events.push_back(parseLine(R"({"seq":6,"type":"turn/end","time":1700000010200,"data":{"turn":2}})"));
    auto created = store.createSession(header, events);
    CHECK(created.ok());
    if (created.ok()) {
      auto indexed_opts = opts;
      indexed_opts.max_materialized_turns = 1;
      indexed_opts.min_materialized_turns = 1;
      indexed_opts.short_session_max_turns = 1;
      indexed_opts.include_trajectory = false;
      auto indexed = dsh::ui::SessionViewProjector::projectIndexedLogFile(store, created.value().logPath(), indexed_opts);
      CHECK(indexed.ok());
      if (indexed.ok()) {
        CHECK(indexed.value().view.has_turn_start);
        CHECK(indexed.value().view.has_request_header);
      }
      auto full_opts = indexed_opts;
      full_opts.max_materialized_turns = 0;
      auto full = dsh::ui::SessionViewProjector::projectIndexedLogFile(store, created.value().logPath(), full_opts);
      CHECK(full.ok());
      if (full.ok()) {
        CHECK(full.value().view.has_turn_start);
        CHECK(full.value().view.has_request_header);
      }
      created.value().close();
    }
  }
  std::filesystem::remove_all(tmp_dir, rm_ec);
}

}  // namespace

int main() {
  testCompactionDeduplicationAndSurfaceProjection();
  testEnglishLocalizationAndHelpers();
  testAgentTeamProjectionAndForkIsolation();
  testV4HeaderCompactionArrayPositionalShadowAndToolCards();
  testSubagentForkSeedAndSettledTrigger();
  testReadImageProjectionFacts();
  testShellTerminalCardVariants();
  testPtcShellSubCallVariants();
  testShellStatuslessExitAndBackgroundContracts();
  testDurablePrunerProjectionRegression();
  testStickyTurnAndRequestHeaderFlags();
  {
    // environment/change 非 surface：全量投影与轻量摘要/尾窗投影都保留最后一个 id，不进入 transcript 展示。
    dsh::compat::SessionEvent first{"environment/change", 0, 100, {{"id", "env-first"}}};
    dsh::compat::SessionEvent second{"environment/change", 1, 200, {{"id", "env-last"}}};
    dsh::ui::SessionViewProjector::Options opts;
    auto full = dsh::ui::SessionViewProjector::projectEvents({first, second}, opts);
    CHECK(full.followed_environment_id == "env-last" && full.items.empty());
    dsh::ui::SessionViewProjector summary(opts);
    for (const auto& ev : {first, second}) {
      dsh::compat::SessionEventEnvelope env;
      env.type = ev.type;
      env.seq = ev.seq;
      env.has_seq = true;
      const std::string raw = ev.data.dump();
      env.data_raw = raw;
      summary.feedSummaryEnvelope(env, raw, 4);
    }
    auto summarized = summary.finish();
    CHECK(summarized.followed_environment_id == "env-last");

    // 磁盘 checkpoint+tail 常规加载（摘要扫全量 + 尾窗投影合并）最终态与全量日志一致。
    const auto tmp_dir = std::filesystem::temp_directory_path() / "dsh_projector_env_indexed_test";
    std::error_code rm_ec;
    std::filesystem::remove_all(tmp_dir, rm_ec);
    {
      dsh::compat::SessionStore store(tmp_dir);
      dsh::compat::SessionHeader header;
      header.id = "projector-env-indexed";
      header.cwd = "E:/ws";
      header.created_at_ms = 1000;
      auto created = store.createSession(header, {first, second});
      CHECK(created.ok());
      if (created.ok()) {
        auto indexed_opts = opts;
        indexed_opts.max_materialized_turns = 2;
        indexed_opts.min_materialized_turns = 1;
        indexed_opts.include_trajectory = false;
        auto indexed = dsh::ui::SessionViewProjector::projectIndexedLogFile(store, created.value().logPath(), indexed_opts);
        CHECK(indexed.ok() && indexed.value().view.followed_environment_id == "env-last");
        created.value().close();
      }
    }
    std::filesystem::remove_all(tmp_dir, rm_ec);
  }

  {
    // 侧栏合并保留本地元数据命中在前，并让 provider 的 matches 序决定远程命中顺序。
    std::vector<dsh::ui::SessionListRow> rows(4);
    rows[0].id = "a"; rows[0].title = L"Local Session"; rows[0].modified_ms = 100;
    rows[1].id = "b"; rows[1].title = L"Beta"; rows[1].modified_ms = 900;
    rows[1].search_snippet = L"needle b"; rows[1].search_rank = 1; rows[1].search_highlights = {{0, 6}};
    rows[2].id = "c"; rows[2].title = L"Gamma"; rows[2].modified_ms = 200;
    rows[2].search_snippet = L"needle c"; rows[2].search_rank = 0; rows[2].search_highlights = {{0, 6}};
    rows[3].id = "d"; rows[3].title = L"Delta"; rows[3].modified_ms = 500;
    rows[3].search_snippet = L"needle d"; rows[3].search_rank = 2; rows[3].search_highlights = {{0, 6}};
    auto remote = dsh::ui::rankSidebarSearchMatches(rows, L"needle", dsh::ui::SessionFilterMode::All, false, 10);
    CHECK(remote.items.size() == 3);
    if (remote.items.size() == 3) {
      CHECK(rows[remote.items[0].session_index].id == "c");
      CHECK(rows[remote.items[1].session_index].id == "b");
      CHECK(rows[remote.items[2].session_index].id == "d");
      CHECK(remote.items[0].from_local == false && rows[remote.items[0].session_index].search_highlights.size() == 1);
    }
    auto capped = dsh::ui::rankSidebarSearchMatches(rows, L"needle", dsh::ui::SessionFilterMode::All, false, 2);
    CHECK(capped.items.size() == 2 && capped.has_more);
    if (capped.items.size() == 2) CHECK(rows[capped.items[0].session_index].id == "c");
    for (auto& row : rows) { row.search_snippet.clear(); row.search_highlights.clear(); row.search_rank = -1; }
    auto local_first = dsh::ui::rankSidebarSearchMatches(rows, L"Local", dsh::ui::SessionFilterMode::All, false, 10);
    CHECK(local_first.items.size() == 1 && local_first.items[0].session_index == 0 && local_first.items[0].from_local);
  }

  {
    // 上游 local tier 规则表：phrases/words（literal）→ provider 序 content → partial → fuzzy，去重并保 hasMore 语义。
    auto rowOf = [](const std::string& id, const std::wstring& title, int64_t ms) {
      dsh::ui::SessionListRow row;
      row.id = id; row.title = title; row.modified_ms = ms;
      return row;
    };
    auto idsOf = [](const dsh::ui::SidebarSearchResultSet& rs, const std::vector<dsh::ui::SessionListRow>& src) {
      std::vector<std::string> out;
      for (const auto& h : rs.items) out.push_back(src[h.session_index].id);
      return out;
    };
    const std::vector<std::string> want4 = {"phrase", "words", "body", "inside"};
    const std::vector<std::string> want2 = {"phrase", "words"};
    {
      std::vector<dsh::ui::SessionListRow> meta_rows = {
          rowOf("inside", L"missingDescription field", 10),
          rowOf("phrase", L"Missing script: desktop:dev", 20),
          rowOf("words", L"script that was missing", 30),
          rowOf("body", L"Startup error", 40)};
      meta_rows[3].search_snippet = L"ERR_PNPM_NO_SCRIPT Missing script"; meta_rows[3].search_rank = 0;
      auto rs = dsh::ui::rankSidebarSearchMatches(meta_rows, L"missing script", dsh::ui::SessionFilterMode::All, false, 10);
      CHECK(idsOf(rs, meta_rows) == want4 && !rs.has_more);
      auto capped = dsh::ui::rankSidebarSearchMatches(meta_rows, L"missing script", dsh::ui::SessionFilterMode::All, false, 2);
      CHECK(idsOf(capped, meta_rows) == want2 && capped.has_more);
    }
    {
      std::vector<dsh::ui::SessionListRow> fetch_rows = {
          rowOf("inside", L"Prefetch scripts", 10), rowOf("word", L"Fetch retry", 20), rowOf("body", L"Startup error", 30)};
      fetch_rows[2].search_snippet = L"fetch failed"; fetch_rows[2].search_rank = 0;
      const std::vector<std::string> want_fetch = {"word", "body", "inside"};
      CHECK(idsOf(dsh::ui::rankSidebarSearchMatches(fetch_rows, L"fetch", dsh::ui::SessionFilterMode::All, false, 10), fetch_rows) == want_fetch);
    }
    {
      std::vector<dsh::ui::SessionListRow> cjk_rows = {
          rowOf("scattered", L"搜索无命中时侧栏显示结果", 10),
          rowOf("adjacent", L"会话搜索结果排序方式", 20),
          rowOf("single", L"搜索设置", 30)};
      const std::vector<std::string> want_cjk = {"adjacent", "scattered"};
      CHECK(idsOf(dsh::ui::rankSidebarSearchMatches(cjk_rows, L"搜索 结果", dsh::ui::SessionFilterMode::All, false, 10), cjk_rows) == want_cjk);
    }
    {
      std::vector<dsh::ui::SessionListRow> fold_rows = {
          rowOf("accented", L"Café notes", 10), rowOf("wide", L"abc report", 20), rowOf("body", L"Startup error", 30)};
      fold_rows[2].search_snippet = L"cafe notes abc"; fold_rows[2].search_rank = 0;
      const std::vector<std::string> want_cafe = {"accented", "body"};
      const std::vector<std::string> want_wide = {"wide", "body"};
      CHECK(idsOf(dsh::ui::rankSidebarSearchMatches(fold_rows, L"cafe notes", dsh::ui::SessionFilterMode::All, false, 10), fold_rows) == want_cafe);
      CHECK(idsOf(dsh::ui::rankSidebarSearchMatches(fold_rows, L"ＡＢＣ", dsh::ui::SessionFilterMode::All, false, 10), fold_rows) == want_wide);
    }
    {
      std::vector<dsh::ui::SessionListRow> mark_rows = {rowOf("title", L"Notes", 10), rowOf("body", L"body", 20)};
      mark_rows[1].search_snippet = L"notes"; mark_rows[1].search_rank = 0;
      const std::vector<std::string> want_mark = {"body", "title"};
      CHECK(idsOf(dsh::ui::rankSidebarSearchMatches(mark_rows, L"\x0301", dsh::ui::SessionFilterMode::All, false, 10), mark_rows) == want_mark);
    }
  }

  {
    // 选区转 Markdown：保留 GFM/TeX 语义，用户气泡与详情块退化为纯文本。
    CHECK(dsh::ui::rangeToMarkdown(L"some **bold** text", L"bold").markdown == L"**bold**");
    CHECK(dsh::ui::rangeToMarkdown(L"大字 **粗体** 小字", L"粗体").markdown == L"**粗体**");
    CHECK(dsh::ui::rangeToMarkdown(L"Hi 👋 there", L"👋").markdown == L"👋");
    CHECK(dsh::ui::rangeToMarkdown(L"### Section **One**", L"ion One").markdown == L"ion **One**");
    CHECK(dsh::ui::rangeToMarkdown(L"### Section **One**", L"Section One").markdown == L"### Section **One**");
    CHECK(dsh::ui::rangeToMarkdown(L"Run `demo_option` and $x^2+1$.", L"demo_option").markdown == L"`demo_option`");
    CHECK(dsh::ui::rangeToMarkdown(L"Run `demo_option` and $x^2+1$.", L"x^2+1").markdown == L"$x^2+1$");
    CHECK(dsh::ui::rangeToMarkdown(L"Inline $$a + b$$ here", L"a + b").markdown == L"$$a + b$$");
    CHECK(dsh::ui::rangeToMarkdown(L"$$\na + b\n$$", L"a + b").markdown == L"$$a + b$$");
    CHECK(dsh::ui::rangeToMarkdown(L"See ![chart](./plot.png) here", L"chart").markdown == L"![chart](./plot.png)");
    const std::wstring refLink = L"Check [Spec][s] next.\n\n[s]: https://example.com/a";
    CHECK(dsh::ui::rangeToMarkdown(refLink, L"Spec").markdown == L"[Spec](https://example.com/a)");
    CHECK(dsh::ui::rangeToMarkdown(refLink, L"Check Spec next.").markdown == L"Check [Spec](https://example.com/a) next.");
    CHECK(dsh::ui::rangeToMarkdown(L"First line  \nSecond line", L"First line\nSecond line").markdown == L"First line\\\nSecond line");

    const std::wstring table = L"| Key | Align | Value |\n| :--- | :---: | ---: |\n| `a` | **center** | 10 \\| 20 |\n| `b` | plain | 30 |";
    CHECK(dsh::ui::rangeToMarkdown(table, L"center").markdown == L"**center**");
    const std::wstring tableRows = L"a\ncenter\n10 | 20\nb\nplain\n30";
    CHECK(dsh::ui::rangeToMarkdown(table, tableRows).markdown ==
          L"| Key | Align | Value |\n| :- | :-: | -: |\n| `a` | **center** | 10 \\| 20 |\n| `b` | plain | 30 |");

    const std::wstring list = L"3. Third item\n4. Fourth item\n   - Nested bullet\n\n- [x] Done task\n- [ ] Pending task";
    CHECK(dsh::ui::rangeToMarkdown(list, L"Fourth item\nNested bullet").markdown == L"4. Fourth item\n   - Nested bullet");
    CHECK(dsh::ui::rangeToMarkdown(list, L"Done task\nPending task").markdown ==
          L"- [x] Done task\n- [ ] Pending task");

    const std::wstring quotes = L"> Quoted **warning** line\n>\n> Second quote line";
    CHECK(dsh::ui::rangeToMarkdown(quotes, L"warning").markdown == L"**warning**");
    CHECK(dsh::ui::rangeToMarkdown(quotes, L"Quoted warning line\nSecond quote line").markdown ==
          L"> Quoted **warning** line\n>\n> Second quote line");

    const std::wstring fence = L"```ts\nconst alpha = readText()\nconst beta = \"```\"\n```";
    CHECK(dsh::ui::rangeToMarkdown(fence, L"readText").markdown == L"```ts\nreadText\n```");
    CHECK(dsh::ui::rangeToMarkdown(fence, L"const beta = \"```\"").markdown ==
          L"````ts\nconst beta = \"```\"\n````");
    dsh::ui::QuoteMarkdownResult unsettled = dsh::ui::rangeToMarkdown(L"streaming", L"streaming", false);
    CHECK(unsettled.markdown == L"streaming" && !unsettled.has_settled_content);

    CHECK(dsh::ui::normalizeUserQuote(L"  > raw **md**\n> [已隐藏]\n") == L"> raw **md**\n> [已隐藏]");
    CHECK(dsh::ui::normalizeDetailQuote(L" a\n\n  b ") == L"a\n\n  b");
    CHECK(dsh::ui::formatQuoteBlock(L"a\n\nb") == L"> a\n> \n> b");

    // 引用切片解析：用户气泡单块、同 Turn 正文跳过详情、跨 Turn/流式/未落定与混合选区拒绝。
    dsh::ui::QuoteSelectionSlice user;
    user.kind = dsh::ui::QuoteSourceKind::UserBubble;
    user.turn_key = L"1";
    user.selected_text = L"> hi\n> [已隐藏]";
    auto userRes = dsh::ui::resolveChatQuoteSelection({user});
    CHECK(userRes.valid && userRes.markdown == L"> hi\n> [已隐藏]");

    dsh::ui::QuoteSelectionSlice proseA;
    proseA.kind = dsh::ui::QuoteSourceKind::AssistantProse;
    proseA.turn_key = L"2";
    proseA.raw_markdown = L"some **bold** text";
    proseA.selected_text = L"bold";
    dsh::ui::QuoteSelectionSlice detail;
    detail.kind = dsh::ui::QuoteSourceKind::Detail;
    detail.turn_key = L"2";
    detail.selected_text = L"thinking";
    dsh::ui::QuoteSelectionSlice proseB;
    proseB.kind = dsh::ui::QuoteSourceKind::AssistantProse;
    proseB.turn_key = L"2";
    proseB.raw_markdown = L"Second para";
    proseB.selected_text = L"Second";
    auto proseRes = dsh::ui::resolveChatQuoteSelection({proseA, detail, proseB});
    CHECK(proseRes.valid && proseRes.markdown == L"**bold**\n\nSecond");

    dsh::ui::QuoteSelectionSlice otherTurn = proseB;
    otherTurn.turn_key = L"3";
    CHECK(!dsh::ui::resolveChatQuoteSelection({proseA, otherTurn}).valid);
    CHECK(!dsh::ui::resolveChatQuoteSelection({user, proseA}).valid);
    dsh::ui::QuoteSelectionSlice streamingProse = proseA;
    streamingProse.streaming = true;
    CHECK(!dsh::ui::resolveChatQuoteSelection({streamingProse}).valid);
    dsh::ui::QuoteSelectionSlice unsettledProse = proseA;
    unsettledProse.settled = false;
    CHECK(!dsh::ui::resolveChatQuoteSelection({unsettledProse}).valid);
    CHECK(!dsh::ui::resolveChatQuoteSelection({}).valid);

    // 整块源切片（whole_block）：保留原始 $$ 围栏与代码围栏，不依赖平铺文本反推
    dsh::ui::QuoteSelectionSlice mathWhole;
    mathWhole.kind = dsh::ui::QuoteSourceKind::AssistantProse;
    mathWhole.turn_key = L"2";
    mathWhole.raw_markdown = L"前文\n\n$$\nE = mc^2\n$$\n\n后文";
    mathWhole.whole_block = true;
    mathWhole.source_start = mathWhole.raw_markdown.find(L"$$");
    mathWhole.source_end = mathWhole.raw_markdown.rfind(L"$$") + 2;
    mathWhole.selected_text = L"E = mc^2";
    auto mathWholeRes = dsh::ui::resolveChatQuoteSelection({mathWhole});
    CHECK(mathWholeRes.valid && mathWholeRes.markdown == L"$$\nE = mc^2\n$$");

    auto detailRes = dsh::ui::resolveChatQuoteSelection({detail});
    CHECK(detailRes.valid && detailRes.markdown == L"thinking");
    dsh::ui::QuoteSelectionSlice detail2;
    detail2.kind = dsh::ui::QuoteSourceKind::Detail;
    detail2.turn_key = L"2";
    detail2.selected_text = L"tail";
    auto detailJoin = dsh::ui::resolveChatQuoteSelection({detail, detail2});
    CHECK(detailJoin.valid && detailJoin.markdown == L"thinking\ntail");
    dsh::ui::QuoteSelectionSlice detailOtherTurn = detail2;
    detailOtherTurn.turn_key = L"4";
    CHECK(!dsh::ui::resolveChatQuoteSelection({detail, detailOtherTurn}).valid);

    // >600 字的用户引用保留完整内容（胶囊仅截断标签）。
    std::wstring longQuote(700, L'长');
    dsh::ui::QuoteSelectionSlice longUser = user;
    longUser.selected_text = longQuote;
    auto longRes = dsh::ui::resolveChatQuoteSelection({longUser});
    CHECK(longRes.valid && longRes.markdown.size() == 700);
  }

  {
    // 输入候选刷新：generation 取消旧节拍，关闭/查询变化/重新打开都会失效旧结果。
    dsh::ui::ComposerCandidateRefreshState refresh;
    const uint64_t gen0 = dsh::ui::openComposerCandidateMenu(refresh);
    CHECK(refresh.open && gen0 == 1u);
    CHECK(dsh::ui::acceptComposerCandidateRefresh(refresh, gen0));
    CHECK(refresh.revision == 1u);
    const uint64_t gen1 = dsh::ui::noteComposerCandidateQuery(refresh);
    CHECK(gen1 != gen0 && refresh.open);
    CHECK(!dsh::ui::acceptComposerCandidateRefresh(refresh, gen0));
    const uint64_t gen2 = dsh::ui::openComposerCandidateMenu(refresh);
    CHECK(gen2 != gen1 && !dsh::ui::acceptComposerCandidateRefresh(refresh, gen1));
    CHECK(dsh::ui::acceptComposerCandidateRefresh(refresh, gen2));
    CHECK(refresh.revision == 2u);
    const uint64_t gen3 = dsh::ui::closeComposerCandidateMenu(refresh);
    CHECK(!refresh.open && !dsh::ui::acceptComposerCandidateRefresh(refresh, gen3));
    const uint64_t gen4 = dsh::ui::openComposerCandidateMenu(refresh);
    CHECK(gen4 != gen3 && !dsh::ui::acceptComposerCandidateRefresh(refresh, gen3));
    CHECK(dsh::ui::acceptComposerCandidateRefresh(refresh, gen4));
    CHECK(refresh.revision == 3u);

    struct CandidateRow {
      std::wstring value;
      std::wstring section;
      bool disabled = false;
    };
    const std::vector<CandidateRow> old_rows = {
        {L"goal", L"", false}, {L"plan", L"", false}, {L"compact", L"", false}};
    CHECK(dsh::ui::preserveComposerCandidateActive(old_rows, 1, old_rows) == 1);
    std::vector<CandidateRow> reordered = {old_rows[1], old_rows[0], old_rows[2]};
    CHECK(dsh::ui::preserveComposerCandidateActive(old_rows, 1, reordered) == 0);
    const std::vector<CandidateRow> removed = {old_rows[0], old_rows[2]};
    CHECK(dsh::ui::preserveComposerCandidateActive(old_rows, 1, removed) == 0);
    const std::vector<CandidateRow> disabled_plan = {{L"plan", L"", true}, {L"goal", L"", false}};
    CHECK(dsh::ui::preserveComposerCandidateActive(old_rows, 1, disabled_plan) == 1);
    const std::vector<CandidateRow> empty_rows;
    CHECK(dsh::ui::preserveComposerCandidateActive(old_rows, 1, empty_rows) == -1);

    std::vector<CandidateRow> rows;
    for (int i = 0; i < 10; ++i) rows.push_back({std::wstring(L"item") + std::to_wstring(i), L"", false});
    const float total = dsh::ui::composerCandidateTotalHeight(rows, 34.f, 23.f, 3.f);
    const float top5 = dsh::ui::composerCandidateItemTop(rows, 5, 34.f, 23.f, 3.f);
    CHECK(total == 340.f);
    CHECK(top5 == 170.f);
    // 高亮位置不变时保留滚动 offset（仅钳制到新总高）；位置变化时把新高亮滚入视口。
    CHECK(dsh::ui::reconcileComposerCandidateOffset(5, 5, 50.f, top5, total, 34.f, 102.f) == 50.f);
    CHECK(dsh::ui::reconcileComposerCandidateOffset(5, 5, 300.f, top5, total, 34.f, 102.f) == 238.f);
    CHECK(dsh::ui::reconcileComposerCandidateOffset(0, 5, 0.f, top5, total, 34.f, 102.f) == 102.f);
    CHECK(dsh::ui::reconcileComposerCandidateOffset(5, 0, 100.f, 0.f, total, 34.f, 102.f) == 0.f);
    const std::vector<CandidateRow> sections = {{L"a", L"", false},
                                                 {L"b", L"A", false},
                                                 {L"c", L"A", false},
                                                 {L"d", L"B", false}};
    CHECK(dsh::ui::composerCandidateItemTop(sections, 1, 34.f, 23.f, 3.f) == 60.f);
    CHECK(dsh::ui::composerCandidateItemTop(sections, 2, 34.f, 23.f, 3.f) == 94.f);
    CHECK(dsh::ui::composerCandidateItemTop(sections, 3, 34.f, 23.f, 3.f) == 154.f);
    CHECK(dsh::ui::composerCandidateTotalHeight(sections, 34.f, 23.f, 3.f) == 188.f);

    // 引用默认图形映射：file/folder/session/browser-tab，无 appearance 回退 @。
    CHECK(dsh::ui::composerReferenceAppearanceForItem(L"dir:src/", L"folder") ==
          dsh::ui::ComposerReferenceAppearance::Folder);
    CHECK(dsh::ui::composerReferenceAppearanceForItem(L"file:src/a.cpp", L"") ==
          dsh::ui::ComposerReferenceAppearance::File);
    CHECK(dsh::ui::composerReferenceAppearanceForItem(L"sess:abc", L"") ==
          dsh::ui::ComposerReferenceAppearance::Session);
    CHECK(dsh::ui::composerReferenceAppearanceForItem(L"tab:42", L"browser-tab") ==
          dsh::ui::ComposerReferenceAppearance::BrowserTab);
    CHECK(dsh::ui::composerReferenceAppearanceForItem(L"cmd:goal", L"goal") ==
          dsh::ui::ComposerReferenceAppearance::None);
    CHECK(dsh::ui::composerReferenceFallbackGlyph() == L'@');
  }

  {
    // 插件工作区纯规则：中英/包名多语言搜索、分组顺序、空组过滤、标签/选择回退与 Connectors 分区键。
    using namespace dsh::ui;
    PluginWorkspaceEntry web;
    web.key = pluginWorkspacePackageSelectionKey("web-search");
    web.label = L"联网搜索";
    web.search_titles = {L"Web Search", L"web-search", L"@deepseek-ai/web-search"};
    web.kind = PluginWorkspaceEntryKind::InstalledPackage;
    CHECK(pluginWorkspaceEntryMatches(web, L""));
    CHECK(pluginWorkspaceEntryMatches(web, L"   "));
    CHECK(pluginWorkspaceEntryMatches(web, L"web"));
    CHECK(pluginWorkspaceEntryMatches(web, L"WEB search"));
    CHECK(pluginWorkspaceEntryMatches(web, L"联网"));
    CHECK(pluginWorkspaceEntryMatches(web, L"deepseek"));
    CHECK(!pluginWorkspaceEntryMatches(web, L"web missing"));
    CHECK(!pluginWorkspaceEntryMatches(web, L"不存在"));

    PluginWorkspaceEntry custom;
    custom.key = pluginWorkspaceCustomSelectionKey("mcp_row_1");
    custom.label = L"我的 MCP";
    custom.search_titles = {L"my-mcp"};
    custom.kind = PluginWorkspaceEntryKind::CustomServer;
    PluginWorkspaceEntry connector;
    connector.key = pluginWorkspaceConnectorSelectionKey("notion");
    connector.label = L"Notion";
    connector.search_titles = {L"Notion", L"notion"};
    connector.kind = PluginWorkspaceEntryKind::OfficialConnector;

    std::vector<PluginWorkspaceGroup> unsorted = {
        {"experimental", L"实验性插件", {web}, true, false},
        {"connectors", L"连接器", {connector}, false, true},
        {"builtin", L"内置插件配置", {web}, false, false},
        {"installed", L"已安装插件", {web}, false, false},
    };
    const auto ordered = sortPluginWorkspaceGroups(unsorted);
    CHECK(ordered.size() == 4);
    CHECK(ordered[0].id == "installed");
    CHECK(ordered[1].id == "builtin");
    CHECK(ordered[2].id == "connectors");
    CHECK(ordered[3].id == "experimental");
    CHECK(pluginWorkspaceGroupRank("installed") == 0);
    CHECK(pluginWorkspaceGroupRank("connectors") == 2);

    const auto webFiltered = filterPluginWorkspaceGroups(ordered, L"WEB");
    CHECK(webFiltered.size() == 3);
    CHECK(webFiltered[0].id == "installed" && webFiltered[0].has_more == false);
    CHECK(webFiltered[2].id == "experimental");
    const auto connectorFiltered = filterPluginWorkspaceGroups(ordered, L"notion");
    CHECK(connectorFiltered.size() == 1 && connectorFiltered[0].id == "connectors");
    const auto noneFiltered = filterPluginWorkspaceGroups(ordered, L"no-such-plugin");
    CHECK(noneFiltered.empty());
    CHECK(pluginWorkspaceSearchEmpty(noneFiltered, L"no-such-plugin"));
    CHECK(!pluginWorkspaceSearchEmpty(ordered, L""));
    CHECK(filterPluginWorkspaceGroups(ordered, L"").size() == ordered.size());

    CHECK(resolvePluginWorkspaceTab("installed", false) == "installed");
    CHECK(resolvePluginWorkspaceTab("discover", true) == "discover");
    CHECK(resolvePluginWorkspaceTab("discover", false) == "installed");
    CHECK(resolvePluginWorkspaceTab("connectors", true) == "installed");
    CHECK(resolvePluginWorkspaceTab("unknown", true) == "installed");

    const std::vector<std::string> available = {web.key, custom.key, connector.key};
    CHECK(pluginWorkspaceSelectionKey("pkg:", "x") == "pkg:x");
    CHECK(pluginWorkspacePackageSelectionKey("x") == "pkg:x");
    CHECK(pluginWorkspaceConnectorSelectionKey("x") == "connector:x");
    CHECK(pluginWorkspaceCustomSelectionKey("x") == "custom:x");
    CHECK(pluginWorkspaceKeyTarget("pkg:x", kPluginWorkspaceSelectionPackagePrefix) == "x");
    CHECK(pluginWorkspaceConnectorsSectionKey() == "section:connectors");
    CHECK(resolvePluginWorkspaceSelection(web.key, available, true) == web.key);
    CHECK(resolvePluginWorkspaceSelection("pkg:removed", available, true).empty());
    CHECK(resolvePluginWorkspaceSelection("section:connectors", available, true) == "section:connectors");
    CHECK(resolvePluginWorkspaceSelection("section:connectors", available, false).empty());
    CHECK(resolvePluginWorkspaceSelection("", available, true).empty());
    CHECK(pluginWorkspaceSelectionIsSection("section:connectors"));
    CHECK(!pluginWorkspaceSelectionIsSection(web.key));
    CHECK(pluginWorkspaceWelcomeVisible(""));
    CHECK(!pluginWorkspaceWelcomeVisible(web.key));
    CHECK(!pluginWorkspaceHeaderDividerVisible(0.f));
    CHECK(!pluginWorkspaceHeaderDividerVisible(0.5f));
    CHECK(pluginWorkspaceHeaderDividerVisible(0.6f));
    CHECK(kPluginWorkspaceHeaderHeight == 52.f);
    CHECK(kPluginWorkspaceContentMaxWidth == 960.f);
    CHECK(kPluginWorkspaceDetailPaddingTop == 44.f);
    CHECK(kPluginWorkspaceRowHeight == 34.f);
  }

  if (g_failures == 0) {
    std::cout << "[PASS] All SessionViewProjector headless tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
