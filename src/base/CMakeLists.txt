add_library(dsh_base STATIC
  utf.cpp
  crypto.cpp
  log.cpp
  pipe_io.cpp
  thread_pool.cpp
)
add_library(dsh::base ALIAS dsh_base)

target_include_directories(dsh_base
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_base
  PRIVATE
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_base PRIVATE bcrypt)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(dsh_base PUBLIC Threads::Threads)
endif()
