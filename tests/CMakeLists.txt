# 统一测试目标注册辅助：按模块子目录组织源码，并为 CTest 自动打上领域标签（支持 `ctest -L <label>` 精准筛选）
function(dsh_add_test)
  cmake_parse_arguments(ARG "NO_CTEST" "TARGET;TEST_NAME" "SOURCES;LIBS;LABELS;DEPENDS" ${ARGN})
  if (NOT ARG_TEST_NAME)
    set(ARG_TEST_NAME "${ARG_TARGET}")
  endif()

  add_executable(${ARG_TARGET} ${ARG_SOURCES})
  target_include_directories(${ARG_TARGET} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(${ARG_TARGET} PRIVATE ${ARG_LIBS} dsh_compile_flags)
  if (ARG_DEPENDS)
    add_dependencies(${ARG_TARGET} ${ARG_DEPENDS})
  endif()

  # NO_CTEST 的目标只构建可执行文件供手动运行，不纳入 CTest（如会操作真实桌面窗口的 CUA 测试）
  if (NOT ARG_NO_CTEST)
    add_test(NAME ${ARG_TEST_NAME} COMMAND ${ARG_TARGET})
    if (ARG_LABELS)
      set_tests_properties(${ARG_TEST_NAME} PROPERTIES LABELS "${ARG_LABELS}")
    endif()
  endif()
endfunction()

# ---- Base / Net ----
dsh_add_test(
  TARGET dsh_tests
  TEST_NAME dsh_base_net_tests
  SOURCES base/base_net_tests.cpp
  LIBS dsh::net dsh::base
  LABELS base net
)

dsh_add_test(
  TARGET dsh_net_schedule_tests
  SOURCES base/net_schedule_tests.cpp
  LIBS dsh::agent dsh::llm dsh::compat dsh::net dsh::base
  LABELS base net schedule
)

# ---- Compat / Account ----
dsh_add_test(
  TARGET dsh_compat_tests
  SOURCES compat/compat_tests.cpp
  LIBS dsh::compat dsh::base
  LABELS compat
)

dsh_add_test(
  TARGET dsh_config_cred_bom_tests
  SOURCES compat/config_cred_bom_tests.cpp
  LIBS dsh::proto dsh::compat dsh::base
  LABELS compat upgrade
)

set(_dsh_account_libs dsh::llm dsh::account dsh::compat dsh::net dsh::base)
if (WIN32)
  list(APPEND _dsh_account_libs ws2_32)
endif()
dsh_add_test(
  TARGET dsh_account_tests
  SOURCES compat/account_tests.cpp
  LIBS ${_dsh_account_libs}
  LABELS compat account
)

# ---- LLM ----
dsh_add_test(
  TARGET dsh_llm_reasoning_retry_tests
  SOURCES llm/reasoning_retry_tests.cpp
  LIBS dsh::llm dsh::compat dsh::net dsh::base
  LABELS llm upgrade
)

# ---- Agent / Exec / Proto ----
dsh_add_test(
  TARGET dsh_agent_tests
  SOURCES agent/agent_tests.cpp
  LIBS dsh::agent dsh::llm dsh::compat dsh::net dsh::base
  LABELS agent llm
)

dsh_add_test(
  TARGET dsh_skills_fork_progress_tests
  SOURCES agent/skills_fork_progress_tests.cpp
  LIBS dsh::plugin dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base
  LABELS agent skills upgrade
)

dsh_add_test(
  TARGET dsh_exec_tests
  SOURCES agent/exec_tests.cpp
  LIBS dsh::exec dsh::agent dsh::net dsh::base
  LABELS agent exec
)

dsh_add_test(
  TARGET dsh_mcp_subagent_tests
  SOURCES agent/mcp_subagent_tests.cpp
  LIBS dsh::proto dsh::agent dsh::llm dsh::compat dsh::net dsh::base
  LABELS agent mcp subagent
)

dsh_add_test(
  TARGET dsh_tool_system_tests
  SOURCES agent/tool_system_tests.cpp
  LIBS dsh::ui_model dsh::plugin dsh::proto dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base dsh::stb dsh::webp
  LABELS agent tools
)

set(_dsh_ptc_libs dsh::ui_model dsh::plugin dsh::proto dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base)
if (WIN32)
  list(APPEND _dsh_ptc_libs psapi)
endif()
dsh_add_test(
  TARGET dsh_ptc_preset_tests
  SOURCES agent/ptc_preset_tests.cpp
  LIBS ${_dsh_ptc_libs}
  LABELS agent ptc
)

dsh_add_test(
  TARGET dsh_rpc_action_cards_tests
  SOURCES agent/rpc_action_cards_tests.cpp
  LIBS dsh::plugin dsh::proto dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base
  LABELS agent rpc
)

dsh_add_test(
  TARGET dsh_ssh_xlsx_tests
  SOURCES agent/ssh_xlsx_tests.cpp
  LIBS dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base dsh::zlib
  LABELS agent ssh
)

# ---- Plugin / Connectors / CUA ----
dsh_add_test(
  TARGET dsh_plugin_tests
  SOURCES plugin/plugin_tests.cpp
  LIBS dsh::ui_model dsh::plugin dsh::proto dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base
  LABELS plugin
)

dsh_add_test(
  TARGET dsh_ui_contrib_runtime_tests
  SOURCES plugin/ui_contrib_runtime_tests.cpp
  LIBS dsh::plugin dsh::proto dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base
  LABELS plugin runtime upgrade
)

set(_dsh_conn_libs dsh::proto dsh::compat dsh::net dsh::base)
if (WIN32)
  list(APPEND _dsh_conn_libs ws2_32)
endif()
dsh_add_test(
  TARGET dsh_connectors_tests
  SOURCES plugin/connectors_tests.cpp
  LIBS ${_dsh_conn_libs}
  LABELS plugin connectors
)

# ---- UI / Projector / Perf ----
dsh_add_test(
  TARGET dsh_projector_tests
  SOURCES ui/projector_tests.cpp
  LIBS dsh::ui_model dsh::agent dsh::compat dsh::base
  LABELS ui projector
)

dsh_add_test(
  TARGET dsh_session_panel_rules_tests
  SOURCES ui/session_panel_rules_tests.cpp
  LIBS dsh::ui_model dsh::exec dsh::agent dsh::plugin dsh::base
  LABELS ui session-panel
)

dsh_add_test(
  TARGET dsh_perf_bench
  SOURCES perf/perf_bench.cpp
  LIBS dsh::ui_model dsh::plugin dsh::agent dsh::compat dsh::base
  LABELS perf
)

if (DSH_BUILD_DESKTOP)
  dsh_add_test(
    TARGET dsh_file_link_tests
    SOURCES ui/file_link_tests.cpp
    LIBS dsh::ui dsh::exec dsh::agent dsh::compat dsh::base elcpp::elcpp
    LABELS ui
  )

  dsh_add_test(
    TARGET dsh_interaction_gate_tests
    SOURCES ui/interaction_gate_tests.cpp
    LIBS dsh::ui dsh::plugin_desktop dsh::plugin dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base elcpp::elcpp
    LABELS ui cua upgrade
  )

  if (WIN32)
    dsh_add_test(
      TARGET dsh_cua_consent_state_tests
      SOURCES plugin/cua_consent_state_tests.cpp
      LIBS dsh::plugin_desktop dsh::plugin dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base
      LABELS plugin cua upgrade
      NO_CTEST
    )

    dsh_add_test(
      TARGET dsh_cua_tests
      SOURCES plugin/cua_tests.cpp
      LIBS dsh::plugin_desktop dsh::plugin dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base
      LABELS plugin cua
      NO_CTEST
    )

    dsh_add_test(
      TARGET dsh_cua_ptc_bridge_tests
      SOURCES plugin/cua_ptc_bridge_tests.cpp
      LIBS dsh::ui_model dsh::plugin_desktop dsh::plugin dsh::exec dsh::agent dsh::llm dsh::compat dsh::net dsh::base
      LABELS plugin cua ptc
      NO_CTEST
    )
  endif()
endif()
