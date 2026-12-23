set(WHALE_ATLAS_ZST "${CMAKE_CURRENT_SOURCE_DIR}/assets/whale_breach_atlas.zst")
set(WHALE_ATLAS_CPP "${CMAKE_CURRENT_BINARY_DIR}/whale_breach_atlas_data.cpp")
add_custom_command(
  OUTPUT "${WHALE_ATLAS_CPP}"
  COMMAND "${CMAKE_COMMAND}"
    -DINPUT_FILE="${WHALE_ATLAS_ZST}"
    -DOUTPUT_FILE="${WHALE_ATLAS_CPP}"
    -DSYMBOL_NAME=kWhaleBreachAtlasZst
    -P "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  DEPENDS "${WHALE_ATLAS_ZST}" "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  COMMENT "Embedding whale breach animation atlas"
)

set(BRAND_ICON_PNG "${CMAKE_SOURCE_DIR}/res/icons/dsh-native-128.png")
set(BRAND_ICON_CPP "${CMAKE_CURRENT_BINARY_DIR}/dsh_brand_icon_data.cpp")
add_custom_command(
  OUTPUT "${BRAND_ICON_CPP}"
  COMMAND "${CMAKE_COMMAND}"
    -DINPUT_FILE="${BRAND_ICON_PNG}"
    -DOUTPUT_FILE="${BRAND_ICON_CPP}"
    -DSYMBOL_NAME=kDshNativeIcon128Png
    -P "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  DEPENDS "${BRAND_ICON_PNG}" "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  COMMENT "Embedding DSH-N native metallic brand icon"
)

# 离线 React 19.3.1 Slot Surface 单文件页面（由 res/surface/build.mjs 预打包并提交）
set(SLOT_SURFACE_HTML "${CMAKE_SOURCE_DIR}/res/surface/surface.html")
set(SLOT_SURFACE_CPP "${CMAKE_CURRENT_BINARY_DIR}/embedded/slot_surface_html.cpp")
add_custom_command(
  OUTPUT "${SLOT_SURFACE_CPP}"
  COMMAND "${CMAKE_COMMAND}"
    -DINPUT_FILE="${SLOT_SURFACE_HTML}"
    -DOUTPUT_FILE="${SLOT_SURFACE_CPP}"
    -DSYMBOL_NAME=kSlotSurfaceHtml
    -DNAMESPACE=dsh::ui
    -P "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  DEPENDS "${SLOT_SURFACE_HTML}" "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  COMMENT "Embedding offline React Slot Surface page"
)

# 批量嵌入应用连接器静态资源（8 图标 + 16 张 2× 预览 PNG）到 dsh::ui 命名空间
function(embed_binary_asset OUT_LIST_VAR INPUT_PATH OUT_BASENAME SYMBOL_NAME)
  set(_out_cpp "${CMAKE_CURRENT_BINARY_DIR}/embedded/${OUT_BASENAME}.cpp")
  add_custom_command(
    OUTPUT "${_out_cpp}"
    COMMAND "${CMAKE_COMMAND}"
      -DINPUT_FILE="${INPUT_PATH}"
      -DOUTPUT_FILE="${_out_cpp}"
      -DSYMBOL_NAME=${SYMBOL_NAME}
      -DNAMESPACE=dsh::ui
      -P "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
    DEPENDS "${INPUT_PATH}" "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
    COMMENT "Embedding UI asset ${SYMBOL_NAME}"
  )
  list(APPEND ${OUT_LIST_VAR} "${_out_cpp}")
  set(${OUT_LIST_VAR} "${${OUT_LIST_VAR}}" PARENT_SCOPE)
endfunction()

set(CONNECTOR_EMBEDDED_ASSETS)
# 连接器图标（7 矢量 SVG + connectors-72.png）
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/connectors-72.png" conn_icon_connectors_png kConnIconConnectorsPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/feishu.svg" conn_icon_feishu_svg kConnIconFeishuSvg)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/wecom.svg" conn_icon_wecom_svg kConnIconWecomSvg)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/dingtalk.svg" conn_icon_dingtalk_svg kConnIconDingtalkSvg)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/tencent-meeting.svg" conn_icon_tencent_meeting_svg kConnIconTencentMeetingSvg)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/notion.svg" conn_icon_notion_svg kConnIconNotionSvg)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/tencent-docs.svg" conn_icon_tencent_docs_svg kConnIconTencentDocsSvg)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/icons/linear.svg" conn_icon_linear_svg kConnIconLinearSvg)
# 连接器 2× 预览图（connectors + 7 官方连接器 × 中英双语，共 16 张 PNG）
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/connectors.png" conn_preview_connectors_png kConnPreviewConnectorsPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/connectors.zh.png" conn_preview_connectors_zh_png kConnPreviewConnectorsZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/feishu.png" conn_preview_feishu_png kConnPreviewFeishuPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/feishu.zh.png" conn_preview_feishu_zh_png kConnPreviewFeishuZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/wecom.png" conn_preview_wecom_png kConnPreviewWecomPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/wecom.zh.png" conn_preview_wecom_zh_png kConnPreviewWecomZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/dingtalk.png" conn_preview_dingtalk_png kConnPreviewDingtalkPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/dingtalk.zh.png" conn_preview_dingtalk_zh_png kConnPreviewDingtalkZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/tencent-meeting.png" conn_preview_tencent_meeting_png kConnPreviewTencentMeetingPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/tencent-meeting.zh.png" conn_preview_tencent_meeting_zh_png kConnPreviewTencentMeetingZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/notion.png" conn_preview_notion_png kConnPreviewNotionPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/notion.zh.png" conn_preview_notion_zh_png kConnPreviewNotionZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/tencent-docs.png" conn_preview_tencent_docs_png kConnPreviewTencentDocsPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/tencent-docs.zh.png" conn_preview_tencent_docs_zh_png kConnPreviewTencentDocsZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/linear.png" conn_preview_linear_png kConnPreviewLinearPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/connectors/previews/linear.zh.png" conn_preview_linear_zh_png kConnPreviewLinearZhPng)
# 内置与实验性插件 2× 预览横幅（中英双语，已压缩优化）
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/computer-use.png" plugin_preview_computer_use_png kPluginPreviewComputerUsePng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/computer-use.zh.png" plugin_preview_computer_use_zh_png kPluginPreviewComputerUseZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/auto-review.png" plugin_preview_auto_review_png kPluginPreviewAutoReviewPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/auto-review.zh.png" plugin_preview_auto_review_zh_png kPluginPreviewAutoReviewZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/badge-skill.png" plugin_preview_badge_skill_png kPluginPreviewBadgeSkillPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/badge-skill.zh.png" plugin_preview_badge_skill_zh_png kPluginPreviewBadgeSkillZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/cot-translation.png" plugin_preview_cot_translation_png kPluginPreviewCotTranslationPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/cot-translation.zh.png" plugin_preview_cot_translation_zh_png kPluginPreviewCotTranslationZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/forge.png" plugin_preview_forge_png kPluginPreviewForgePng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/forge.zh.png" plugin_preview_forge_zh_png kPluginPreviewForgeZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/plugin-market.png" plugin_preview_plugin_market_png kPluginPreviewPluginMarketPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/plugin-market.zh.png" plugin_preview_plugin_market_zh_png kPluginPreviewPluginMarketZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/ralph.png" plugin_preview_ralph_png kPluginPreviewRalphPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/ralph.zh.png" plugin_preview_ralph_zh_png kPluginPreviewRalphZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-auto-resume.png" plugin_preview_session_auto_resume_png kPluginPreviewSessionAutoResumePng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-auto-resume.zh.png" plugin_preview_session_auto_resume_zh_png kPluginPreviewSessionAutoResumeZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-inspector.png" plugin_preview_session_inspector_png kPluginPreviewSessionInspectorPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-inspector.zh.png" plugin_preview_session_inspector_zh_png kPluginPreviewSessionInspectorZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-search.png" plugin_preview_session_search_png kPluginPreviewSessionSearchPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-search.zh.png" plugin_preview_session_search_zh_png kPluginPreviewSessionSearchZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-titles.png" plugin_preview_session_titles_png kPluginPreviewSessionTitlesPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/session-titles.zh.png" plugin_preview_session_titles_zh_png kPluginPreviewSessionTitlesZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/terminal-tools.png" plugin_preview_terminal_tools_png kPluginPreviewTerminalToolsPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/terminal-tools.zh.png" plugin_preview_terminal_tools_zh_png kPluginPreviewTerminalToolsZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/timeline.png" plugin_preview_timeline_png kPluginPreviewTimelinePng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/timeline.zh.png" plugin_preview_timeline_zh_png kPluginPreviewTimelineZhPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/voice-input.png" plugin_preview_voice_input_png kPluginPreviewVoiceInputPng)
embed_binary_asset(CONNECTOR_EMBEDDED_ASSETS "${CMAKE_SOURCE_DIR}/res/plugins/previews/voice-input.zh.png" plugin_preview_voice_input_zh_png kPluginPreviewVoiceInputZhPng)

add_library(dsh_ui STATIC
  "${WHALE_ATLAS_CPP}"
  "${BRAND_ICON_CPP}"
  "${SLOT_SURFACE_CPP}"
  ${CONNECTOR_EMBEDDED_ASSETS}
  plugin_ui/plugin_modal_host.cpp
  plugin_ui/plugin_ui_gateway.cpp
  plugin_ui/ui_browser_bridge.cpp
  plugin_ui/ui_browser_bridge_lifecycle.cpp
  plugin_ui/ui_plugin_host.cpp
  plugin_ui/ui_plugin_host_external.cpp
  plugin_ui/ui_plugin_host_surface.cpp
  plugin_ui/ui_plugin_slots.cpp
  plugin_ui/ui_plugin_slots_worktree.cpp
  surface/slot_broker.cpp
  surface/slot_surface.cpp
  surface/slot_surface_demo.cpp
  state/account_controller.cpp
  state/app_controller.cpp
  state/app_controller_ui_state.cpp
  state/app_controller_run_state.cpp
  state/app_controller_preferences.cpp
  state/app_controller_clipboard.cpp
  state/app_controller_commands.cpp
  state/app_controller_composer.cpp
  state/app_controller_composer_panel.cpp
  state/app_controller_dock.cpp
  state/app_controller_models.cpp
  state/app_controller_auxiliary.cpp
  state/app_controller_plugin.cpp
  state/app_controller_plugin_ext.cpp
  state/app_controller_projection.cpp
  state/app_controller_projection_history.cpp
  state/app_controller_projection_actions.cpp
  state/app_controller_history.cpp
  state/app_controller_schedule.cpp
  state/app_controller_session.cpp
  state/app_controller_session_actions.cpp
  state/app_controller_sidebar.cpp
  state/app_controller_ssh.cpp
  state/app_controller_turn.cpp
  state/app_controller_turn_dispatch.cpp
  state/app_controller_turn_compact.cpp
  state/app_controller_update.cpp
  state/connectors_controller.cpp
  state/dock_file_link.cpp
  state/dock_file_ops.cpp
  state/dock_file_ops_scan.cpp
  state/dock_file_tree_state.cpp
  state/dock_workbench_persist.cpp
  state/dock_workbench_agent_terminal.cpp
  state/dock_workbench_state.cpp
  state/dock_workbench_tabs.cpp
  state/dock_workbench_terminal.cpp
  state/interaction_gate.cpp
  state/session_log_ops.cpp
  theme/dsh_icons.cpp
  theme/dsh_theme.cpp
  theme/i18n_catalog.cpp
  theme/motion_primitives.cpp
  theme/shortcut_catalog.cpp
  widgets/dsh_segmented_slider.cpp
  widgets/dsh_tooltip.cpp
  widgets/form_controls.cpp
  widgets/markdown_image_cache.cpp
  widgets/native_file_drag.cpp
  widgets/open_in_app.cpp
  widgets/view_common.cpp
  widgets/view_common_tooltips.cpp
  views/shell/workbench_view.cpp
  views/shell/account_notifications_view.cpp
  views/shell/recovery_banner_view.cpp
  views/shell/sidebar_view.cpp
  views/shell/sidebar_category_view.cpp
  views/shell/sidebar_search_view.cpp
  views/shell/sidebar_workspace_tree.cpp
  views/shell/sidebar_hover_cards.cpp
  views/shell/sidebar_session_row.cpp
  views/shell/pages_view.cpp
  views/shell/dock_view.cpp
  views/shell/browser_control_ui.cpp
  views/shell/browser_visual_overlay.cpp
  views/shell/dock_file_view.cpp
  views/shell/dock_chat_view.cpp
  views/shell/dock_terminal_view.cpp
  views/shell/dock_guide_view.cpp
  views/shell/dock_file_navigator.cpp
  views/shell/dock_office_view.cpp
  views/shell/dock_forge_view.cpp
  views/shell/dock_forge_review.cpp
  views/shell/dock_review_view.cpp
  views/shell/modals_view.cpp
  views/shell/ssh_workspace_modal.cpp
  views/shell/update_views.cpp
  views/chat/action_card_view.cpp
  views/chat/chat_cards_view.cpp
  views/chat/chat_center_view.cpp
  views/chat/chat_center_view_helpers.cpp
  views/chat/chat_center_view_width_handles.cpp
  views/chat/chat_plugin_slots_view.cpp
  views/chat/chat_stats_view.cpp
  views/chat/chat_header_view.cpp
  views/chat/session_panel_view.cpp
  views/chat/session_panel_row.cpp
  views/chat/chat_item_view.cpp
  views/chat/chat_user_image.cpp
  views/chat/chat_turn_tail_view.cpp
  views/chat/chat_context_view.cpp
  views/chat/chat_process_view.cpp
  views/chat/chat_process_items_view.cpp
  views/chat/composer_add_menu_view.cpp
  views/chat/composer_dock_view.cpp
  views/chat/composer_dock_command_popup.cpp
  views/chat/composer_editor_primitives.cpp
  views/chat/composer_plan_seat.cpp
  views/chat/composer_preset_notice.cpp
  views/chat/composer_prompts_view.cpp
  views/chat/composer_session_drop.cpp
  views/chat/composer_status_bar.cpp
  views/chat/composer_view.cpp
  views/chat/browser_action_row.cpp
  views/chat/cua_action_row.cpp
  views/chat/cua_prompt_seats.cpp
  views/chat/hero_controls_view.cpp
  views/chat/hero_headline_view.cpp
  views/chat/hero_whale_view.cpp
  views/chat/image_gallery.cpp
  views/chat/plugin_recommendation_card.cpp
  views/chat/ptc_subcall_view.cpp
  views/chat/tool_card_blocks.cpp
  views/chat/tool_card_io_plan_blocks.cpp
  views/chat/tool_card_rich_blocks.cpp
  views/chat/tool_card_view.cpp
  views/chat/turn_navigator_view.cpp
  views/chat/workflow_run_view.cpp
  views/schedules/schedule_artwork.cpp
  views/schedules/schedule_delivery_history.cpp
  views/schedules/schedule_detail_view.cpp
  views/schedules/schedule_editor_fields.cpp
  views/schedules/schedule_format.cpp
  views/schedules/schedule_manager_view.cpp
  views/schedules/schedule_pickers.cpp
  views/settings/chat_import_modal.cpp
  views/settings/settings_dialog.cpp
  views/settings/settings_account_view.cpp
  views/settings/settings_general_controls.cpp
  views/settings/settings_general_view.cpp
  views/settings/settings_presets_view.cpp
  views/settings/settings_ssh_view.cpp
  views/settings/settings_ssh_modals.cpp
  views/settings/settings_shortcuts_modal.cpp
  views/settings/models_view.cpp
  views/settings/models_auxiliary.cpp
  views/settings/models_list.cpp
  views/settings/models_catalog.cpp
  views/settings/models_editor.cpp
  views/settings/models_form_sections.cpp
  views/plugins/connector_account_view.cpp
  views/plugins/connectors_tab_view.cpp
  views/plugins/cua_cast_window.cpp
  views/plugins/cua_cast_window_sync.cpp
  views/plugins/cua_config_card.cpp
  views/plugins/cua_pip_window.cpp
  views/plugins/cua_settings_sections.cpp
  views/plugins/cua_window_helpers.cpp
  views/plugins/custom_mcp_views.cpp
  views/plugins/forge_host_config_view.cpp
  views/plugins/market_detail_view.cpp
  views/plugins/market_sources_modal.cpp
  views/plugins/mcp_import_modal.cpp
  views/plugins/plugin_form_primitives.cpp
  views/plugins/plugin_install_modal.cpp
  views/plugins/plugin_install_modals.cpp
  views/plugins/plugins_artwork.cpp
  views/plugins/plugins_config_cards.cpp
  views/plugins/plugins_detail_view.cpp
  views/plugins/plugins_header_bar.cpp
  views/plugins/plugins_preview_assets.cpp
  views/plugins/plugins_schema_form.cpp
  views/plugins/plugins_view.cpp
  views/plugins/read_aloud_config_card.cpp
  views/plugins/risk_confirm_modal.cpp
  views/plugins/timeline_config_card.cpp
  views/plugins/voice_config_card.cpp
  views/inspect/trajectory_view.cpp
  views/inspect/trajectory_inspector_view.cpp
  views/inspect/timeline_widgets.cpp
  views/inspect/timeline_widgets_task_views.cpp
  views/inspect/timeline_actions_view.cpp
  views/inspect/timeline_panel_view.cpp
  views/inspect/timeline_schedule_view.cpp
  views/inspect/timeline_schedule_view_helpers.cpp
  views/inspect/timeline_details_view.cpp
  views/inspect/team_panel_view.cpp
  views/inspect/jobs_panel_view.cpp
)
add_library(dsh::ui ALIAS dsh_ui)

target_include_directories(dsh_ui
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_ui
  PUBLIC
    dsh::ui_model
    dsh::plugin
    dsh::account
    dsh::exec
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::update
    dsh::net
    dsh::base
    elcpp::elcpp
  PRIVATE
    dsh::plugin_desktop
    dsh::proto
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_ui PRIVATE ws2_32 shlwapi)
endif()

# 为 dsh_ui 启用稳定的标准库与 JSON 预编译头，跳过纯二进制资源嵌入文件以加速增量与全量构建
set_source_files_properties(
  "${WHALE_ATLAS_CPP}"
  "${BRAND_ICON_CPP}"
  "${SLOT_SURFACE_CPP}"
  ${CONNECTOR_EMBEDDED_ASSETS}
  PROPERTIES SKIP_PRECOMPILE_HEADERS ON
)
target_precompile_headers(dsh_ui PRIVATE
  <algorithm>
  <cstdint>
  <functional>
  <memory>
  <optional>
  <string>
  <string_view>
  <unordered_map>
  <utility>
  <vector>
  <nlohmann/json.hpp>
)
