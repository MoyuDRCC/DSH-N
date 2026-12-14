add_library(dsh_account STATIC
  loopback_callback.cpp
  deepseek_auth_api.cpp
  deepseek_account.cpp
  deepseek_chat_export.cpp
)
add_library(dsh::account ALIAS dsh_account)

target_include_directories(dsh_account
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_account
  PUBLIC
    dsh::compat
    dsh::net
    dsh::base
    dsh::json
  PRIVATE
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_account PRIVATE ws2_32 shell32)
endif()
