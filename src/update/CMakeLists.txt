add_library(dsh_update STATIC
  semver.cpp
  github_release_feed.cpp
  update_installer.cpp
  update_coordinator.cpp
  update_coordinator_commands.cpp
)
add_library(dsh::update ALIAS dsh_update)

target_include_directories(dsh_update
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(dsh_update
  PUBLIC
    dsh::compat
    dsh::net
    dsh::base
    dsh::json
  PRIVATE
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_update PRIVATE shell32)
endif()
