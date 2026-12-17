add_executable(dsh_desktop
  main.cpp
  crash_guard.cpp
)
target_link_libraries(dsh_desktop
  PRIVATE
    dsh::ui
    elcpp::elcpp
    dsh_compile_flags
)
if (TARGET el_devtools)
  target_link_libraries(dsh_desktop PRIVATE el_devtools)
endif()
if (WIN32)
  # 嵌入 Windows EXE / 任务栏 / 默认窗口多尺寸图标资源
  target_sources(dsh_desktop PRIVATE dsh_desktop.rc)
  target_link_libraries(dsh_desktop PRIVATE psapi)
  # GUI 子系统链接，同时保留 main() 入口与控制台诊断能力
  target_link_options(dsh_desktop PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
  # 同步托盘专用多 DPI 图标到可执行目录旁
  add_custom_command(TARGET dsh_desktop POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:dsh_desktop>/icons"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_SOURCE_DIR}/res/icons/dsh-native-tray.ico"
      "$<TARGET_FILE_DIR:dsh_desktop>/icons/dsh-native-tray.ico"
  )
  # 同步预编译 PDFium 运行库（支持完整 PDF 光栅化与文本选区；缺失时 el_pdf 自动回退 Windows.Data.Pdf）
  set(DSH_PDFIUM_DLL "${CMAKE_SOURCE_DIR}/third_party/pdfium/win-x64/pdfium.dll")
  if (CMAKE_SIZEOF_VOID_P EQUAL 8 AND EXISTS "${DSH_PDFIUM_DLL}")
    add_custom_command(TARGET dsh_desktop POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${DSH_PDFIUM_DLL}"
        "$<TARGET_FILE_DIR:dsh_desktop>/pdfium.dll"
    )
  endif()
  # 隔离桌面端单文件无头 CUA 代理（与 dsh_desktop.exe 输出至同一目录，供 Windows Sandbox / 远程 VM 复用）
  add_executable(dsh_cua_agent
    cua_agent_main.cpp
  )
  target_link_libraries(dsh_cua_agent
    PRIVATE
      dsh::plugin_desktop
      ws2_32
      shell32
      dsh_compile_flags
  )
  add_dependencies(dsh_desktop dsh_cua_agent)
else()
  # Linux 无 .rc 内嵌资源：同步透明 PNG 窗口与托盘图标到可执行目录旁
  add_custom_command(TARGET dsh_desktop POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:dsh_desktop>/icons"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_SOURCE_DIR}/res/icons/dsh-native-256.png"
      "$<TARGET_FILE_DIR:dsh_desktop>/icons/dsh-native-256.png"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_SOURCE_DIR}/res/icons/dsh-native-tray-64.png"
      "$<TARGET_FILE_DIR:dsh_desktop>/icons/dsh-native-tray-64.png"
  )
endif()
