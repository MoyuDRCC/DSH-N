#pragma once

#include "ui/state/app_controller.h"

namespace dsh::ui {

inline SessionViewProjector::Options makeOptsFromPrefs(const AppController::LiveProjectionPrefs& prefs,
                                                std::string session_id,
                                                std::string workspace_utf8,
                                                const agent::ToolRegistry* tools,
                                                bool session_live,
                                                bool include_trajectory,
                                                bool skip_initial_system_prompt = false,
                                                int max_materialized_turns = 0,
                                               std::string session_origin = {},
                                                std::optional<std::string> initial_header_preset = std::nullopt,
                                                TrFn tr = {}) {
  SessionViewProjector::Options opts;
  opts.session_id = std::move(session_id);
  opts.workspace_utf8 = std::move(workspace_utf8);
  opts.session_origin = std::move(session_origin);
  opts.initial_header_preset = initial_header_preset.value_or("");
  opts.step_display_mode = prefs.step_display_mode;
  opts.step_collapse_timing = prefs.step_collapse_timing;
  opts.folded_replies = prefs.folded_replies;
  opts.english = prefs.english;
  opts.tr = std::move(tr);
  opts.language = prefs.language;
  opts.session_live = session_live;
  opts.include_trajectory = include_trajectory;
  opts.skip_initial_system_prompt = skip_initial_system_prompt;
  opts.max_materialized_turns = max_materialized_turns;
  opts.tools = tools;
  return opts;
}

inline bool isDefaultExpandedToolItem(const ChatDisplayItem& it) {
  if (it.kind != ChatDisplayItem::Kind::ToolCall) return false;
  if (it.tool_variant == ToolVariant::Question) return true;
  return it.tool_has_plan_review;
}

}  // namespace dsh::ui
