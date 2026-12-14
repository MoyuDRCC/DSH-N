#include "agent/todo_reminder.h"

#include <algorithm>
#include <deque>
#include <string>

namespace dsh::agent {

namespace {

struct TodoEntry {
  std::string content;
  std::string status;  // "pending" | "in_progress" | "completed"
};

constexpr std::string_view kTodoWriteToolName = "todo_write";
constexpr std::string_view kReminderSourceKind = "todo-reminder";

constexpr std::string_view kReminderPrefix =
    "<system-reminder>\n"
    "An open task list has remained unchanged while the work continued. Reconcile it with actual "
    "progress before proceeding when the list is still useful. Invoke `todo_write` with `todos` set "
    "to the entire replacement array: move finished work to `completed` as soon as it finishes, "
    "mark work currently underway `in_progress`, and leave later work `pending`. Rebuild the array "
    "when its items no longer match the task. If tracking adds no value, clear the recorded list "
    "with `todos: []`. Keep this maintenance note out of the response to the user.\n\n"
    "Current todo list:";

constexpr std::string_view kReminderSuffix = "</system-reminder>";
constexpr std::string_view kTruncationNotice =
    "[todo items outside this excerpt omitted; rebuild or clear the list instead of guessing their contents]";

std::string renderBoundedReminder(const std::vector<TodoEntry>& todos, size_t max_chars) {
  std::vector<std::string> lines;
  lines.reserve(todos.size());
  for (size_t i = 0; i < todos.size(); ++i) {
    lines.push_back(std::to_string(i + 1) + ". [" + todos[i].status + "] " +
                    nlohmann::json(todos[i].content).dump());
  }

  std::string complete(kReminderPrefix);
  for (const auto& ln : lines) {
    complete.push_back('\n');
    complete.append(ln);
  }
  complete.push_back('\n');
  complete.append(kReminderSuffix);
  if (complete.size() <= max_chars) return complete;

  // 超出预算时锚定首个未完成项：优先保留紧邻前一条已完成项、锚点及其后续项，最后向前填充剩余预算
  size_t first_unfinished = 0;
  for (size_t i = 0; i < todos.size(); ++i) {
    if (todos[i].status != "completed") {
      first_unfinished = i;
      break;
    }
  }

  const size_t min_chars =
      kReminderPrefix.size() + 1 + kTruncationNotice.size() + 1 + kReminderSuffix.size();
  std::deque<std::string> kept;
  size_t chars = min_chars;
  auto take = [&](const std::string& line, bool prepend) -> bool {
    const size_t cost = 1 + line.size();
    if (chars + cost > max_chars) return false;
    if (prepend) kept.push_front(line);
    else kept.push_back(line);
    chars += cost;
    return true;
  };

  if (first_unfinished < lines.size() && take(lines[first_unfinished], false)) {
    size_t before_end = first_unfinished;
    if (before_end > 0) {
      if (take(lines[before_end - 1], true)) {
        --before_end;
      } else {
        before_end = 0;
      }
    }
    for (size_t i = first_unfinished + 1; i < lines.size(); ++i) {
      if (!take(lines[i], false)) break;
    }
    for (size_t i = before_end; i > 0; --i) {
      if (!take(lines[i - 1], true)) break;
    }
  }

  std::string out(kReminderPrefix);
  for (const auto& ln : kept) {
    out.push_back('\n');
    out.append(ln);
  }
  out.push_back('\n');
  out.append(kTruncationNotice);
  out.push_back('\n');
  out.append(kReminderSuffix);
  return out;
}

std::string extractUserMessageSourceKind(const compat::SessionEvent& ev) {
  if (!ev.data.is_object()) return {};
  if (ev.data.contains("source") && ev.data["source"].is_object()) {
    return ev.data["source"].value("kind", std::string{});
  }
  if (ev.data.contains("message") && ev.data["message"].is_object() &&
      ev.data["message"].contains("source") && ev.data["message"]["source"].is_object()) {
    return ev.data["message"]["source"].value("kind", std::string{});
  }
  return {};
}

}  // namespace

std::optional<llm::Message> buildTodoReminderIfDue(
    const std::vector<compat::SessionEvent>& events,
    const std::vector<llm::ToolSchema>& active_tools,
    int interval_steps,
    size_t max_chars) {
  if (interval_steps <= 0) return std::nullopt;
  const bool has_todo_tool = std::any_of(active_tools.begin(), active_tools.end(),
                                         [](const llm::ToolSchema& t) { return t.name == kTodoWriteToolName; });
  if (!has_todo_tool) return std::nullopt;

  // 折叠会话日志，追踪最新未完成列表及距上次锚点（todo/write 或 todo-reminder）的助手消息数
  std::optional<std::vector<TodoEntry>> unfinished;
  int assistant_since_anchor = 0;

  auto applyTodosArray = [&](const nlohmann::json& arr) {
    std::vector<TodoEntry> next;
    for (const auto& item : arr) {
      if (!item.is_object()) continue;
      TodoEntry te;
      te.content = item.value("content", std::string{});
      te.status = item.value("status", std::string{"pending"});
      if (!te.content.empty()) next.push_back(std::move(te));
    }
    const bool has_open = std::any_of(next.begin(), next.end(),
                                      [](const TodoEntry& t) { return t.status != "completed"; });
    unfinished = has_open ? std::optional<std::vector<TodoEntry>>(std::move(next)) : std::nullopt;
    assistant_since_anchor = 0;
  };

  for (const auto& ev : events) {
    if (ev.type == "todo/write" || ev.type == "todo/update") {
      if (ev.data.is_object() && ev.data.contains("todos") && ev.data["todos"].is_array()) {
        applyTodosArray(ev.data["todos"]);
      } else {
        unfinished.reset();
        assistant_since_anchor = 0;
      }
    } else if (ev.type == "tool/result" && ev.data.is_object() &&
               ev.data.value("name", std::string{}) == kTodoWriteToolName &&
               !ev.data.value("isError", false) &&
               ev.data.contains("meta") && ev.data["meta"].is_object() &&
               ev.data["meta"].contains("todos") && ev.data["meta"]["todos"].is_array()) {
      // 兼容旧版未单独落盘 todo/write 的历史会话日志
      applyTodosArray(ev.data["meta"]["todos"]);
    } else if (ev.type == "user/message" && extractUserMessageSourceKind(ev) == kReminderSourceKind) {
      assistant_since_anchor = 0;
    } else if (ev.type == "assistant/message" && unfinished.has_value()) {
      ++assistant_since_anchor;
    }
  }

  if (!unfinished.has_value() || assistant_since_anchor < interval_steps) {
    return std::nullopt;
  }

  const std::string text = renderBoundedReminder(*unfinished, max_chars);
  llm::Message msg;
  msg.role = llm::Message::Role::User;
  msg.source = {
      {"kind", kReminderSourceKind},
      {"form", "snapshot"},
      {"sections", nlohmann::json::array({{{"name", kReminderSourceKind}, {"text", text}}})},
  };
  msg.content.push_back({llm::ContentBlock::Type::Text, text});
  return msg;
}

}  // namespace dsh::agent
