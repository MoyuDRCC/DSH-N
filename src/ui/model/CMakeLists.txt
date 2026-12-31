add_library(dsh_ui_model STATIC
  activity_rules.cpp
  ../theme/failure_copy.cpp
  process_grouper.cpp
  ptc_projection.cpp
  quote_markdown.cpp
  quote_markdown_parse.cpp
  secret_text_masker.cpp
  session_projector.cpp
  session_projector_feed.cpp
  session_projector_output.cpp
  session_projector_indexed.cpp
  session_projector_messages.cpp
  session_projector_messages_tools.cpp
  session_activity_hub.cpp
  session_panel_budget.cpp
  sidebar_search_index.cpp
  stats_projector.cpp
  subagent_catalog_store.cpp
  tool_card_projector.cpp
  tool_card_projector_attach.cpp
  trajectory_projector.cpp
)
add_library(dsh::ui_model ALIAS dsh_ui_model)

target_include_directories(dsh_ui_model
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(dsh_ui_model
  PUBLIC
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::base
    dsh::json
  PRIVATE
    dsh_compile_flags
)
