cmake_minimum_required(VERSION 3.25)
if (POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
endif()

project(dsh_native VERSION 0.4.1 LANGUAGES C CXX)
# 与原版 DSH 发布版本号保持一致（prerelease 为空时自动退化为纯三段版本号）
set(DSH_APP_VERSION_PRERELEASE "alpha.1")
if (DSH_APP_VERSION_PRERELEASE)
  set(DSH_APP_VERSION "${PROJECT_VERSION}-${DSH_APP_VERSION_PRERELEASE}")
  set(DSH_DEFAULT_UPDATE_CHANNEL "develop")
else()
  set(DSH_APP_VERSION "${PROJECT_VERSION}")
  set(DSH_DEFAULT_UPDATE_CHANNEL "stable")
endif()

if (APPLE)
  message(FATAL_ERROR "DSH-N 仅支持 Windows x64 与 Linux x64，不支持 macOS。")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(cmake/DshOptions.cmake)
include(cmake/DshDeps.cmake)
dsh_setup_third_party()

# ---- 编译器公共接口目标（严格隔离，绝不污染三方或 elcpp 子目录） ----
add_library(dsh_compile_flags INTERFACE)
if (MSVC)
  target_compile_options(dsh_compile_flags INTERFACE
    /utf-8 /W4 /permissive- /EHsc /MP
    $<$<CONFIG:Release>:/O2>
  )
  target_compile_definitions(dsh_compile_flags INTERFACE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
    DSH_APP_VERSION="${DSH_APP_VERSION}"
    DSH_DEFAULT_UPDATE_CHANNEL="${DSH_DEFAULT_UPDATE_CHANNEL}"
    DSH_APP_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    DSH_APP_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    DSH_APP_VERSION_PATCH=${PROJECT_VERSION_PATCH}
  )
elseif (UNIX AND NOT APPLE)
  target_compile_options(dsh_compile_flags INTERFACE
    -Wall -Wextra -Wpedantic -Wno-missing-field-initializers -fPIC
    $<$<CONFIG:Release>:-O2>
  )
  target_compile_definitions(dsh_compile_flags INTERFACE
    DSH_APP_VERSION="${DSH_APP_VERSION}"
    DSH_DEFAULT_UPDATE_CHANNEL="${DSH_DEFAULT_UPDATE_CHANNEL}"
    DSH_APP_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    DSH_APP_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    DSH_APP_VERSION_PATCH=${PROJECT_VERSION_PATCH}
  )
  if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(dsh_compile_flags INTERFACE -finput-charset=UTF-8 -fexec-charset=UTF-8)
  endif()
endif()

# ---- 核心静态库：严格无环 DAG ----
add_subdirectory(src/base)
add_subdirectory(src/net)
add_subdirectory(src/compat)
add_subdirectory(src/update)
add_subdirectory(src/account)
add_subdirectory(src/llm)
add_subdirectory(src/agent)
add_subdirectory(src/exec)
add_subdirectory(src/proto)
add_subdirectory(src/plugin)
add_subdirectory(src/ui/model)

# ---- 无头 CLI（零 UI 依赖） ----
if (DSH_BUILD_CLI)
  add_subdirectory(src/app_cli)
endif()

# ---- 原生桌面端（接入 elcpp） ----
if (DSH_BUILD_DESKTOP)
  dsh_setup_elcpp()
  add_subdirectory(src/ui)
  add_subdirectory(src/app_desktop)
endif()

# ---- 单元测试 ----
if (DSH_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
  enable_testing()
  add_subdirectory(tests)
endif()
