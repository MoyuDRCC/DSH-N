set(DSH_NET_SOURCES
  url.cpp
  proxy_policy.cpp
  tcp_socket.cpp
  http1_transport.cpp
  http1_transport_helpers.cpp
  sse_parser.cpp
)
if (WIN32)
  list(APPEND DSH_NET_SOURCES tls_schannel_win.cpp)
else()
  list(APPEND DSH_NET_SOURCES tls_mbedtls_linux.cpp)
endif()

add_library(dsh_net STATIC ${DSH_NET_SOURCES})
add_library(dsh::net ALIAS dsh_net)

target_include_directories(dsh_net
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_net
  PUBLIC
    dsh::base
  PRIVATE
    dsh_compile_flags
    dsh::zlib
)
if (WIN32)
  target_link_libraries(dsh_net PRIVATE secur32 crypt32 ws2_32)
else()
  target_link_libraries(dsh_net PRIVATE dsh::mbedtls)
endif()
