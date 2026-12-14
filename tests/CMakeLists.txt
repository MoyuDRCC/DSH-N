add_executable(dsh_tests
  base_net_tests.cpp
)
target_link_libraries(dsh_tests
  PRIVATE
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_base_net_tests COMMAND dsh_tests)

add_executable(dsh_compat_tests
  compat_tests.cpp
)
target_link_libraries(dsh_compat_tests
  PRIVATE
    dsh::compat
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_compat_tests COMMAND dsh_compat_tests)

add_executable(dsh_agent_tests
  agent_tests.cpp
)
target_link_libraries(dsh_agent_tests
  PRIVATE
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_agent_tests COMMAND dsh_agent_tests)

add_executable(dsh_exec_tests
  exec_tests.cpp
)
target_link_libraries(dsh_exec_tests
  PRIVATE
    dsh::exec
    dsh::agent
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_exec_tests COMMAND dsh_exec_tests)

add_executable(dsh_mcp_subagent_tests
  mcp_subagent_tests.cpp
)
target_link_libraries(dsh_mcp_subagent_tests
  PRIVATE
    dsh::proto
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_mcp_subagent_tests COMMAND dsh_mcp_subagent_tests)

add_executable(dsh_projector_tests
  projector_tests.cpp
)
target_link_libraries(dsh_projector_tests
  PRIVATE
    dsh::ui_model
    dsh::agent
    dsh::compat
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_projector_tests COMMAND dsh_projector_tests)

add_executable(dsh_perf_bench
  perf_bench.cpp
)
target_link_libraries(dsh_perf_bench
  PRIVATE
    dsh::ui_model
    dsh::plugin
    dsh::agent
    dsh::compat
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_perf_bench COMMAND dsh_perf_bench)

add_executable(dsh_plugin_tests
  plugin_tests.cpp
)
target_link_libraries(dsh_plugin_tests
  PRIVATE
    dsh::ui_model
    dsh::plugin
    dsh::proto
    dsh::exec
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_plugin_tests COMMAND dsh_plugin_tests)

add_executable(dsh_account_tests
  account_tests.cpp
)
target_link_libraries(dsh_account_tests
  PRIVATE
    dsh::llm
    dsh::account
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_account_tests PRIVATE ws2_32)
endif()
add_test(NAME dsh_account_tests COMMAND dsh_account_tests)

add_executable(dsh_tool_system_tests
  tool_system_tests.cpp
)
target_link_libraries(dsh_tool_system_tests
  PRIVATE
    dsh::ui_model
    dsh::plugin
    dsh::proto
    dsh::exec
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_tool_system_tests COMMAND dsh_tool_system_tests)

add_executable(dsh_ptc_preset_tests
  ptc_preset_tests.cpp
)
target_link_libraries(dsh_ptc_preset_tests
  PRIVATE
    dsh::ui_model
    dsh::plugin
    dsh::proto
    dsh::exec
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_ptc_preset_tests PRIVATE psapi)
endif()
add_test(NAME dsh_ptc_preset_tests COMMAND dsh_ptc_preset_tests)

add_executable(dsh_net_schedule_tests
  net_schedule_tests.cpp
)
target_link_libraries(dsh_net_schedule_tests
  PRIVATE
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_net_schedule_tests COMMAND dsh_net_schedule_tests)

add_executable(dsh_rpc_action_cards_tests
  rpc_action_cards_tests.cpp
)
target_link_libraries(dsh_rpc_action_cards_tests
  PRIVATE
    dsh::plugin
    dsh::proto
    dsh::exec
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
add_test(NAME dsh_rpc_action_cards_tests COMMAND dsh_rpc_action_cards_tests)

add_executable(dsh_ssh_xlsx_tests
  ssh_xlsx_tests.cpp
)
target_link_libraries(dsh_ssh_xlsx_tests
  PRIVATE
    dsh::exec
    dsh::agent
    dsh::llm
    dsh::compat
    dsh::net
    dsh::base
    dsh::zlib
    dsh_compile_flags
)
add_test(NAME dsh_ssh_xlsx_tests COMMAND dsh_ssh_xlsx_tests)

add_executable(dsh_connectors_tests
  connectors_tests.cpp
)
target_link_libraries(dsh_connectors_tests
  PRIVATE
    dsh::proto
    dsh::compat
    dsh::net
    dsh::base
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_connectors_tests PRIVATE ws2_32)
endif()
add_test(NAME dsh_connectors_tests COMMAND dsh_connectors_tests)

if (DSH_BUILD_DESKTOP)
  add_executable(dsh_file_link_tests
    file_link_tests.cpp
  )
  target_link_libraries(dsh_file_link_tests
    PRIVATE
      dsh::ui
      dsh::exec
      dsh::agent
      dsh::compat
      dsh::base
      elcpp::elcpp
      dsh_compile_flags
  )
  add_test(NAME dsh_file_link_tests COMMAND dsh_file_link_tests)

  if (WIN32)
    add_executable(dsh_cua_tests
      cua_tests.cpp
    )
    target_link_libraries(dsh_cua_tests
      PRIVATE
        dsh::plugin_desktop
        dsh::plugin
        dsh::exec
        dsh::agent
        dsh::llm
        dsh::compat
        dsh::net
        dsh::base
        dsh_compile_flags
    )
    add_test(NAME dsh_cua_tests COMMAND dsh_cua_tests)

    add_executable(dsh_cua_hybrid_tests
      cua_hybrid_tests.cpp
    )
    target_link_libraries(dsh_cua_hybrid_tests
      PRIVATE
        dsh::plugin_desktop
        dsh::plugin
        dsh::exec
        dsh::agent
        dsh::llm
        dsh::compat
        dsh::net
        dsh::base
        dsh_compile_flags
    )
    add_dependencies(dsh_cua_hybrid_tests dsh_cua_agent)
    add_test(NAME dsh_cua_hybrid_tests COMMAND dsh_cua_hybrid_tests)
  endif()
endif()
