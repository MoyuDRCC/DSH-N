cmake_minimum_required(VERSION 3.20)

add_library(dsh_plugin_sdk INTERFACE)
add_library(dsh::plugin_sdk ALIAS dsh_plugin_sdk)

target_include_directories(dsh_plugin_sdk
  INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_compile_features(dsh_plugin_sdk INTERFACE cxx_std_20)
