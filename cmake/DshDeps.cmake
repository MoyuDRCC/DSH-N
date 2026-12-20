# 第三方与内部依赖接入（Windows x64 + Linux x64 交叉编译零外部摩擦）

function(dsh_setup_third_party)
  if (NOT TARGET dsh::json)
    add_library(dsh_json INTERFACE)
    add_library(dsh::json ALIAS dsh_json)
    target_include_directories(dsh_json SYSTEM INTERFACE "${CMAKE_SOURCE_DIR}/third_party")
  endif()

  if (NOT TARGET dsh::stb)
    add_library(dsh_stb INTERFACE)
    add_library(dsh::stb ALIAS dsh_stb)
    target_include_directories(dsh_stb SYSTEM INTERFACE "${CMAKE_SOURCE_DIR}/third_party/stb")
  endif()

  # 内置 libwebp 编解码通用 C 路径，用于跨平台 WebP 读取校验与透明图规范化编码
  if (NOT TARGET dsh::webp)
    file(GLOB WEBP_ENCODER_SOURCES CONFIGURE_DEPENDS
      "${CMAKE_SOURCE_DIR}/third_party/webp/src/enc/*.c"
      "${CMAKE_SOURCE_DIR}/third_party/webp/src/dec/*.c"
      "${CMAKE_SOURCE_DIR}/third_party/webp/src/dsp/*.c"
      "${CMAKE_SOURCE_DIR}/third_party/webp/src/utils/*.c"
      "${CMAKE_SOURCE_DIR}/third_party/webp/sharpyuv/*.c"
    )
    set(WEBP_UNSUPPORTED_SIMD "avx2|msa|mips32|mips_dsp_r2")
    if (NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64|armv8.*)$")
      string(APPEND WEBP_UNSUPPORTED_SIMD "|neon")
    endif()
    list(FILTER WEBP_ENCODER_SOURCES EXCLUDE REGEX "_(${WEBP_UNSUPPORTED_SIMD})\\.c$")
    add_library(dsh_webp STATIC ${WEBP_ENCODER_SOURCES})
    add_library(dsh::webp ALIAS dsh_webp)
    target_include_directories(dsh_webp SYSTEM PUBLIC
      "${CMAKE_SOURCE_DIR}/third_party/webp"
      "${CMAKE_SOURCE_DIR}/third_party/webp/src"
    )
  endif()

  if (NOT TARGET dsh::zstd)
    add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/zstd" "${CMAKE_BINARY_DIR}/_deps/zstd" EXCLUDE_FROM_ALL)
  endif()

  if (NOT TARGET dsh::zlib)
    add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/zlib" "${CMAKE_BINARY_DIR}/_deps/zlib" EXCLUDE_FROM_ALL)
  endif()

  if (NOT TARGET dsh::mbedtls)
    add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/mbedtls" "${CMAKE_BINARY_DIR}/_deps/mbedtls" EXCLUDE_FROM_ALL)
  endif()

  if (NOT TARGET dsh::libssh2)
    add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/libssh2" "${CMAKE_BINARY_DIR}/_deps/libssh2" EXCLUDE_FROM_ALL)
  endif()

  if (NOT TARGET dsh::quickjs)
    add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/quickjs-ng" "${CMAKE_BINARY_DIR}/_deps/quickjs-ng" EXCLUDE_FROM_ALL)
  endif()
endfunction()

function(dsh_setup_elcpp)
  if (NOT DSH_BUILD_DESKTOP)
    return()
  endif()

  if (DSH_ELCPP_MODE STREQUAL "SUBDIRECTORY" OR DSH_ELCPP_MODE STREQUAL "FETCH")
    set(EL_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
    set(EL_BUILD_SDK OFF CACHE BOOL "" FORCE)
    set(EL_ENABLE_LTCG ${DSH_ENABLE_LTCG} CACHE BOOL "" FORCE)
    set(EL_ENABLE_VULKAN ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_MATH ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_MERMAID ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_MARKDOWN ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_TERMINAL ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_EDITOR ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_DOCK ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_SPREADSHEET ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_DOCX ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_PPTX ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_PDF ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_WEBVIEW ON CACHE BOOL "" FORCE)
    set(EL_ENABLE_INSPECTOR ${DSH_ELCPP_INSPECTOR} CACHE BOOL "" FORCE)
    set(EL_ENABLE_AUTOMATION ${DSH_ELCPP_AUTOMATION} CACHE BOOL "" FORCE)

    if (DSH_ELCPP_MODE STREQUAL "SUBDIRECTORY" AND EXISTS "${DSH_ELCPP_DIR}/CMakeLists.txt")
      add_subdirectory("${DSH_ELCPP_DIR}" "${CMAKE_BINARY_DIR}/_deps/elcpp" EXCLUDE_FROM_ALL)
    else()
      include(FetchContent)
      message(STATUS "DSH-N: 本地未检测到 ${DSH_ELCPP_DIR}，自动通过 FetchContent 拉取 elcpp (${DSH_ELCPP_GIT_REPOSITORY} @ ${DSH_ELCPP_GIT_TAG})")
      FetchContent_Declare(
        elcpp
        GIT_REPOSITORY "${DSH_ELCPP_GIT_REPOSITORY}"
        GIT_TAG        "${DSH_ELCPP_GIT_TAG}"
        GIT_SHALLOW    TRUE
      )
      FetchContent_MakeAvailable(elcpp)
    endif()
    if (NOT TARGET elcpp::elcpp)
      add_library(elcpp::elcpp ALIAS el_app)
    endif()
  elseif (DSH_ELCPP_MODE STREQUAL "SDK")
    find_package(elcpp REQUIRED)
  else()
    message(FATAL_ERROR "不支持的 DSH_ELCPP_MODE: ${DSH_ELCPP_MODE}（仅支持 SUBDIRECTORY、FETCH 或 SDK）")
  endif()
endfunction()
