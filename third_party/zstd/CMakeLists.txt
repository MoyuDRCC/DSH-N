file(GLOB ZSTD_COMMON_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/common/*.c")
file(GLOB ZSTD_COMPRESS_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/compress/*.c")
file(GLOB ZSTD_DECOMPRESS_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/decompress/*.c")

add_library(dsh_zstd STATIC
  ${ZSTD_COMMON_SRCS}
  ${ZSTD_COMPRESS_SRCS}
  ${ZSTD_DECOMPRESS_SRCS}
)
add_library(dsh::zstd ALIAS dsh_zstd)

target_include_directories(dsh_zstd
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/common"
)
target_compile_definitions(dsh_zstd
  PRIVATE
    ZSTD_DISABLE_ASM=1
    XXH_NAMESPACE=ZSTD_
)
if (MSVC)
  target_compile_options(dsh_zstd PRIVATE /W0 /O2)
else()
  target_compile_options(dsh_zstd PRIVATE -w -fPIC -O2)
endif()
