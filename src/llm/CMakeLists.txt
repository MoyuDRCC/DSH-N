add_library(dsh_llm STATIC
  types.cpp
  output_cap.cpp
  auxiliary_model.cpp
  replay_transform.cpp
  messages_protocol.cpp
  openai_protocol.cpp
  gemini_protocol.cpp
  extended_protocols.cpp
  extended_protocols_bedrock.cpp
  provider_route_utils.cpp
  provider_catalog.cpp
  provider_catalog_table.cpp
  provider_registry.cpp
  provider_support.cpp
  provider_crypto.cpp
  provider_exec.cpp
  provider_aws.cpp
  provider_aws_sso.cpp
  provider_google.cpp
  provider_http.cpp
  provider_http_auth.cpp
  provider_http_stream.cpp
  provider_login.cpp
  provider_login_grant.cpp
  deepseek/image_geometry.cpp
  deepseek/image_normalizer.cpp
  deepseek/ds_files_service.cpp
  deepseek/ds_models_catalog.cpp
)
add_library(dsh::llm ALIAS dsh_llm)

target_include_directories(dsh_llm
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_llm
  PUBLIC
    dsh::account
    dsh::compat
    dsh::net
    dsh::base
    dsh::json
  PRIVATE
    dsh::stb
    dsh::webp
    dsh_compile_flags
)

if (WIN32)
  target_link_libraries(dsh_llm PRIVATE ole32)
endif()
