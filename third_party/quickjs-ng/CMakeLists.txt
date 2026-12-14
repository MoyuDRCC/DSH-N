add_library(dsh_quickjs STATIC
  dtoa.c
  libregexp.c
  libunicode.c
  quickjs.c
)
add_library(dsh::quickjs ALIAS dsh_quickjs)

set_target_properties(dsh_quickjs PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS ON
)

target_compile_definitions(dsh_quickjs PRIVATE
  QUICKJS_NG_BUILD
  _GNU_SOURCE
)
if (WIN32)
  target_compile_definitions(dsh_quickjs PRIVATE
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0601
    _CRT_SECURE_NO_WARNINGS
    _CRT_NONSTDC_NO_DEPRECATE
  )
endif()

target_include_directories(dsh_quickjs SYSTEM PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
)

if (MSVC)
  target_compile_options(dsh_quickjs PRIVATE
    /utf-8 /W0 /experimental:c11atomics $<$<CONFIG:Release>:/O2>
  )
  # 对齐官方 QuickJS-NG 配置：Windows 默认线程栈仅 1MB，将保留栈提升至 8MB（按需提交页，零额外常驻内存）
  target_link_options(dsh_quickjs INTERFACE /STACK:8388608)
else()
  target_compile_options(dsh_quickjs PRIVATE
    -w -funsigned-char -fPIC $<$<CONFIG:Release>:-O2>
  )
  find_package(Threads)
  target_link_libraries(dsh_quickjs PUBLIC m ${CMAKE_DL_LIBS} ${CMAKE_THREAD_LIBS_INIT})
endif()
