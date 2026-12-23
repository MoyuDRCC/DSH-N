add_library(dsh_compat STATIC
  paths.cpp
  locks.cpp
  zstd_frames.cpp
  session_codec.cpp
  session_store.cpp
  session_store_scan.cpp
  session_migration.cpp
  session_migration_v1_v2.cpp
  session_migration_v2_v3.cpp
  session_migration_v3_v4.cpp
  session_export.cpp
  session_export_archive.cpp
  storage_json.cpp
  workspace_v3.cpp
  credentials_yaml_internal.cpp
  credentials.cpp
  authorization.cpp
  credential_template.cpp
  cordis_yaml_utils.cpp
  cordis_yaml_utils_entry.cpp
  cordis_profile_loader.cpp
  cordis_profile_loader_cua.cpp
  cordis_profile_loader_apply.cpp
  cordis_patch_sync.cpp
  cordis_patch_sync_render.cpp
  cordis_mcp_patch.cpp
  cordis_mcp_patch_render.cpp
  mcp_server_validation.cpp
  config_store.cpp
  compaction_config.cpp
  cordis_profile_loader_compaction.cpp
  attachments.cpp
  ds_session_log_slice.cpp
  otlp_session_log.cpp
  ssh_host_store.cpp
  xlsx_reader.cpp
  zip_archive.cpp
  tar_gz_archive.cpp
)
add_library(dsh::compat ALIAS dsh_compat)

target_include_directories(dsh_compat
  PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(dsh_compat
  PUBLIC
    dsh::base
    dsh::json
  PRIVATE
    dsh::zstd
    dsh::zlib
    dsh_compile_flags
)
if (WIN32)
  target_link_libraries(dsh_compat PRIVATE advapi32)
endif()
