set(PTC_COMPILER_JS "${CMAKE_SOURCE_DIR}/res/ptc/ptc_ts_compiler.min.js")
set(PTC_COMPILER_EMBEDDED_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/ptc_ts_compiler_embedded.cpp")
add_custom_command(
  OUTPUT "${PTC_COMPILER_EMBEDDED_CPP}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
  COMMAND "${CMAKE_COMMAND}"
    -DINPUT_FILE="${PTC_COMPILER_JS}"
    -DOUTPUT_FILE="${PTC_COMPILER_EMBEDDED_CPP}"
    -DSYMBOL_NAME=kPtcTsCompilerJs
    -DNAMESPACE=dsh::exec
    -P "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  DEPENDS "${PTC_COMPILER_JS}" "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake"
  COMMENT "Embedding PTC TypeScript compiler bundle into C++"
)

set(DSH_EXEC_SOURCES
  world/observed_files.cpp
  world/gitignore_matcher.cpp
  world/file_search.cpp
  world/patch_applier.cpp
  world/linked_worktree.cpp
  world/local_world.cpp
  world/world_registry.cpp
  runtime/shell_probe.cpp
  runtime/job_manager.cpp
  runtime/persistent_shell.cpp
  ptc/qjs_value_bridge.cpp
  ptc/ptc_js_runtime.cpp
  ptc/ptc_ipc_channel.cpp
  ptc/ptc_worker_client.cpp
  tools/builtin_tools.cpp
  tools/host_tools.cpp
  tools/fs_search_tools.cpp
  tools/shell_job_tools.cpp
  tools/web_fetch_tool.cpp
  tools/goal_schedule_tools.cpp
  tools/goal_tools.cpp
  tools/interaction_tools.cpp
  tools/extra_workspace_tools.cpp
  tools/present_tool.cpp
  tools/office_sheet_helpers.cpp
  tools/office_tools.cpp
  ssh/ssh_config.cpp
  ssh/ssh_auth.cpp
  ssh/ssh_host_connection.cpp
  ssh/ssh_host_sftp.cpp
  ssh/ssh_session_pool.cpp
  ssh/ssh_world.cpp
  ssh/ssh_tools.cpp
)
if (WIN32)
  list(APPEND DSH_EXEC_SOURCES
    runtime/win_managed_process.cpp
    runtime/sandbox_win.cpp
  )
else()
  list(APPEND DSH_EXEC_SOURCES runtime/sandbox_linux.cpp)
endif()

add_library(dsh_exec STATIC ${DSH_EXEC_SOURCES})
add_library(dsh::exec ALIAS dsh_exec)

target_include_directories(dsh_exec
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_exec
  PUBLIC
    dsh::agent
    dsh::net
    dsh::base
    dsh::json
  PRIVATE
    dsh::compat
    dsh::quickjs
    dsh::libssh2
    dsh::mbedtls
    dsh::zlib
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_exec PRIVATE advapi32 gdi32)
endif()

# PTC 独立 worker 进程（仅 QuickJS + JSON，不链接 agent/UI；随 dsh_exec 依赖一起构建）
add_executable(dsh_ptc_worker
  ptc/worker/ptc_worker_main.cpp
  ptc/worker/ptc_worker_session.cpp
  ptc/ptc_ipc_channel.cpp
  ptc/qjs_value_bridge.cpp
  ptc/qjs_ts_compiler.cpp
  "${PTC_COMPILER_EMBEDDED_CPP}")
target_include_directories(dsh_ptc_worker PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(dsh_ptc_worker PRIVATE dsh::quickjs dsh::json dsh_compile_flags)
add_dependencies(dsh_exec dsh_ptc_worker)
