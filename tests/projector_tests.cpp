#include "base/utf.h"
#include "compat/session_store.h"
#include "ui/model/session_projector.h"

#include <iostream>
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
  CHECK(comp_item != nullptr);
  if (comp_item) {
    CHECK(comp_item->shadowed_event_count == 4);  // seq 2, 5, 7, 8 按活跃位置切片精确遮蔽且保护 seq 0 system/message
    CHECK(comp_item->compaction_summary_utf8.find("Primary Request") != std::string::npos);
    CHECK(comp_item->compaction_summary_utf8.find("Next Step") != std::string::npos);
  }
  CHECK(ws_item != nullptr && ws_item->tool_summary == L"cpp20 coroutines, conpty win11");
  CHECK(fork_item != nullptr && fork_item->title == L"分叉子代理" && fork_item->tool_summary == L"auditor");
  CHECK(patch_item != nullptr && patch_item->tool_file_path == L"src/a.cpp" && patch_item->diff_added == 1);
  CHECK(mcp_item != nullptr && mcp_item->title == L"MCP · github" && mcp_item->tool_summary == L"search_code");
}

}  // namespace

int main() {
  testCompactionDeduplicationAndSurfaceProjection();
  testEnglishLocalizationAndHelpers();
  testAgentTeamProjectionAndForkIsolation();
  testV4HeaderCompactionArrayPositionalShadowAndToolCards();

  if (g_failures == 0) {
    std::cout << "[PASS] All SessionViewProjector headless tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
