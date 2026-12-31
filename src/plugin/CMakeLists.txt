# 将 4 篇官方连接器入口 SKILL.md 嵌入 dsh::plugin 命名空间（供桌面端与 dsh_cli 共享）
function(embed_plugin_binary_asset OUT_LIST_VAR INPUT_PATH OUT_BASENAME SYMBOL_NAME)
  set(_out_cpp "${CMAKE_CURRENT_BINARY_DIR}/embedded/${OUT_BASENAME}.cpp")
  add_custom_command(
    OUTPUT "${_out_cpp}"
    COMMAND "${CMAKE_COMMAND}"
      -DINPUT_FILE="${INPUT_PATH}"
      -DOUTPUT_FILE="${_out_cpp}"
      -DSYMBOL_NAME=${SYMBOL_NAME}
      -DNAMESPACE=dsh::plugin
      -P "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
    DEPENDS "${INPUT_PATH}" "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
    COMMENT "Embedding connector skill ${SYMBOL_NAME}"
  )
  list(APPEND ${OUT_LIST_VAR} "${_out_cpp}")
  set(${OUT_LIST_VAR} "${${OUT_LIST_VAR}}" PARENT_SCOPE)
endfunction()

set(CONNECTOR_SKILL_EMBEDDED_ASSETS)
embed_plugin_binary_asset(CONNECTOR_SKILL_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/skills/feishu.md" conn_skill_feishu_md kConnSkillFeishuMd)
embed_plugin_binary_asset(CONNECTOR_SKILL_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/skills/wecom.md" conn_skill_wecom_md kConnSkillWecomMd)
embed_plugin_binary_asset(CONNECTOR_SKILL_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/skills/dingtalk.md" conn_skill_dingtalk_md kConnSkillDingtalkMd)
embed_plugin_binary_asset(CONNECTOR_SKILL_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/skills/tencent-meeting.md" conn_skill_tencent_meeting_md kConnSkillTencentMeetingMd)
embed_plugin_binary_asset(CONNECTOR_SKILL_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/badge/dsh-badge.png" plugin_badge_png kPluginBadgePng)

add_library(dsh_plugin STATIC
  ${CONNECTOR_SKILL_EMBEDDED_ASSETS}
  plugin_context.cpp
  host_api_dispatcher.cpp
  host_api_dispatcher_dispatch.cpp
  agent_hook_bridge.cpp
  services/ui_contribution_store.cpp
  services/ui_contribution_store_views.cpp
  services/host_query_service.cpp
  services/host_query_search.cpp
  services/host_query_remote.cpp
  native_plugin_host.cpp
  script_plugin_runtime.cpp
  script_plugin_runtime_events.cpp
  bundle_plugin.cpp
  plugin_compatibility.cpp
  plugin_manager.cpp
  plugin_manager_install.cpp
  services/connector_account_service.cpp
  services/cli_process_runner.cpp
  services/cli_account_service.cpp
  services/upstream_skills_service.cpp
  services/mcp_tool_loader.cpp
  services/mcp_manager_service.cpp
  builtins/builtin_host_commands.cpp
  builtins/builtin_plugins.cpp
  builtins/connector_runtime_plugin.cpp
  builtins/connectors_service.cpp
  builtins/official_connectors_catalog.cpp
  builtins/cli_connector_installers.cpp
  builtins/cli_connector_accounts.cpp
  builtins/official_connectors_plugin.cpp
  builtins/plugin_dev_tools_plugin.cpp
  builtins/subagent_plugin.cpp
  builtins/web_search_providers.cpp
  builtins/web_search_plugin.cpp
  builtins/core_runtime_plugins.cpp
  builtins/agent_team_tools.cpp
  builtins/agent_team_messaging_tools.cpp
  builtins/agent_team_task_tools.cpp
  builtins/auto_review_plugin.cpp
  builtins/auto_review_protocol.cpp
  builtins/auto_review_exchange.cpp
  builtins/auto_review_compaction.cpp
  builtins/worktree_plugin.cpp
  builtins/worktree_plugin_git.cpp
  builtins/session_search_plugin.cpp
  builtins/session_tools_plugins.cpp
  builtins/observability_plugins.cpp
  builtins/timeline_store.cpp
  builtins/timeline_store_control.cpp
  builtins/timeline_store_context.cpp
  builtins/timeline_checkpoint.cpp
  builtins/timeline_reports.cpp
  builtins/timeline_tools.cpp
  builtins/timeline_plugin.cpp
  builtins/terminal_tools_plugin.cpp
  builtins/terminal_tools_screen.cpp
  builtins/chat_import_plugin.cpp
  builtins/plugin_market_fetcher.cpp
  builtins/plugin_market_plugin.cpp
  builtins/ssh_plugin.cpp
  builtins/action_cards_plugin.cpp
  builtins/forge_gitlab_client.cpp
  builtins/forge_plugin.cpp
  services/forge_service.cpp
  builtins/browser_use_plugin.cpp
  builtins/browser_use_plugin_runtime.cpp
  builtins/cli_subagents_protocol.cpp
  builtins/cli_subagents_plugin.cpp
  builtins/session_messaging_tools.cpp
  builtins/session_auto_resume_plugin.cpp
  builtins/sidechat_plugin.cpp
  builtins/telemetry_otel_plugin.cpp
)
add_library(dsh::plugin ALIAS dsh_plugin)

target_include_directories(dsh_plugin
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(dsh_plugin
  PUBLIC
    dsh::exec
    dsh::agent
    dsh::llm
    dsh::proto
    dsh::compat
    dsh::net
    dsh::base
    dsh::json
  PRIVATE
    dsh::account
    dsh::quickjs
    dsh::zlib
    dsh_compile_flags
)

if (DSH_BUILD_DESKTOP)
  add_library(dsh_plugin_desktop STATIC
    desktop/desktop_builtins.cpp
    desktop/computer_use_plugin.cpp
    desktop/cua/cua_apps_windows.cpp
    desktop/cua/cua_coord_tracker.cpp
    desktop/cua/cua_uia.cpp
    desktop/cua/cua_uia_patterns.cpp
    desktop/cua/cua_uia_diff.cpp
    desktop/cua/cua_capture.cpp
    desktop/cua/cua_wgc_stream.cpp
    desktop/cua/cua_input.cpp
    desktop/cua/cua_input_primitives.cpp
    desktop/cua/cua_bg_input.cpp
    desktop/cua/cua_consent.cpp
    desktop/cua/cua_consent_store.cpp
    desktop/cua/cua_ptc_bridge.cpp
    desktop/cua/cua_protocol.cpp
    desktop/cua/cua_program_host.cpp
    desktop/cua/cua_skill.cpp
  desktop/cua/cua_guidance.cpp
    desktop/cua/cua_window_watch.cpp
    desktop/cua/cua_border_overlay.cpp
    desktop/cua/cua_virtual_pointer.cpp
    desktop/visual/agent_feedback_motion.cpp
    desktop/cua/cua_yield_guard.cpp
    desktop/cua/cua_local_backend.cpp
    desktop/cua/cua_local_preview.cpp
    desktop/cua/cua_runtime_hub.cpp
    desktop/audio/deepseek_audio_client.cpp
    desktop/audio/pcm_audio_player.cpp
    desktop/voice_input_plugin.cpp
    desktop/read_aloud_plugin.cpp
    desktop/read_aloud_text.cpp
  )
  add_library(dsh::plugin_desktop ALIAS dsh_plugin_desktop)

  target_include_directories(dsh_plugin_desktop
    PUBLIC
      "${CMAKE_SOURCE_DIR}/src"
    PRIVATE
      "${CMAKE_SOURCE_DIR}/third_party"
  )

  target_link_libraries(dsh_plugin_desktop
    PUBLIC
      dsh::plugin
    PRIVATE
      dsh::account
      dsh_compile_flags
  )

  if (WIN32)
    target_link_libraries(dsh_plugin_desktop PRIVATE
      ws2_32 iphlpapi winmm user32 gdi32 dwmapi d3d11 dxgi ole32 oleaut32 runtimeobject shell32 propsys)
  endif()
endif()
