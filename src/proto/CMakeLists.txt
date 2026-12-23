add_library(dsh_proto STATIC
  mcp_oauth.cpp
  mcp_oauth_session.cpp
  mcp_stdio_transport.cpp
  mcp_sse_transport.cpp
  mcp_client.cpp
  mcp_probe.cpp
  mcp_config_importer_adapters.cpp
  mcp_config_importer.cpp
  lsp_client.cpp
  rpc/stdio_frame_channel.cpp
  rpc/jsonrpc_peer.cpp
  rpc/sdk_server.cpp
  rpc/sdk_server_sessions.cpp
  rpc/acp_codec.cpp
  rpc/acp_server.cpp
)
add_library(dsh::proto ALIAS dsh_proto)

target_include_directories(dsh_proto
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_proto
  PUBLIC
    dsh::agent
    dsh::compat
    dsh::net
    dsh::base
    dsh::json
  PRIVATE
    dsh::account
    dsh::exec
    dsh_compile_flags
)
