# DSH-N 构建配置开关
set(DSH_ELCPP_MODE "SUBDIRECTORY" CACHE STRING "elcpp 接入方式: SUBDIRECTORY（优先本地目录，缺失自动 FetchContent）、FETCH 或 SDK")
set_property(CACHE DSH_ELCPP_MODE PROPERTY STRINGS "SUBDIRECTORY" "FETCH" "SDK")

set(_dsh_default_elcpp_dir "${CMAKE_SOURCE_DIR}/../elcpp")
if (DEFINED ENV{DSH_ELCPP_DIR} AND NOT "$ENV{DSH_ELCPP_DIR}" STREQUAL "")
  set(_dsh_default_elcpp_dir "$ENV{DSH_ELCPP_DIR}")
endif()
set(DSH_ELCPP_DIR "${_dsh_default_elcpp_dir}" CACHE PATH "SUBDIRECTORY 模式下 elcpp 源码路径（默认同级 ../elcpp，可通过环境变量 DSH_ELCPP_DIR 覆写）")
set(DSH_ELCPP_GIT_REPOSITORY "https://github.com/MoyuDRCC/elcpp.git" CACHE STRING "FetchContent 自动拉取 elcpp 时的 Git 仓库地址")
set(DSH_ELCPP_GIT_TAG "main" CACHE STRING "FetchContent 自动拉取 elcpp 时的 Git 分支/标签/提交")

option(DSH_BUILD_DESKTOP "构建原生桌面端 dsh_desktop" ON)
option(DSH_BUILD_CLI     "构建无头命令行 dsh_cli" ON)
option(DSH_BUILD_TESTS   "构建单元测试 dsh_tests" ON)
option(DSH_ENABLE_LTCG   "Release 开启 LTCG / LTO" OFF)
option(DSH_ELCPP_INSPECTOR  "启用 elcpp 内嵌 DevTools Inspector（Release 默认关闭，零字节开销）" OFF)
option(DSH_ELCPP_AUTOMATION "启用 elcpp 本机 LocalPipe 自动化协议（Release 默认关闭，零字节开销）" OFF)
