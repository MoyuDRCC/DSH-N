file(GLOB DSH_MBEDTLS_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/library/*.c")

add_library(dsh_mbedtls STATIC ${DSH_MBEDTLS_SRCS})
add_library(dsh::mbedtls ALIAS dsh_mbedtls)

target_include_directories(dsh_mbedtls
  SYSTEM PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/library"
)

target_compile_definitions(dsh_mbedtls PRIVATE _CRT_SECURE_NO_WARNINGS)

if (WIN32)
  target_link_libraries(dsh_mbedtls PUBLIC bcrypt ws2_32)
endif()

if (MSVC)
  target_compile_options(dsh_mbedtls PRIVATE /W0 /O2)
else()
  target_compile_options(dsh_mbedtls PRIVATE -w -fPIC -O2)
endif()
