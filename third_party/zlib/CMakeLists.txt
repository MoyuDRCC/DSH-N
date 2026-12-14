file(GLOB DSH_ZLIB_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.c")

add_library(dsh_zlib STATIC ${DSH_ZLIB_SRCS})
add_library(dsh::zlib ALIAS dsh_zlib)

target_include_directories(dsh_zlib SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(dsh_zlib
  PUBLIC
    Z_PREFIX=1
  PRIVATE
    _CRT_SECURE_NO_WARNINGS
)

if (MSVC)
  target_compile_options(dsh_zlib PRIVATE /W0 /O2)
else()
  target_compile_options(dsh_zlib PRIVATE -w -fPIC -O2 -DHAVE_UNISTD_H=1 -DHAVE_STDARG_H=1)
endif()
