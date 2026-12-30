; DeepSeek Harness Native (DSH-N) Windows 安装向导脚本（NSIS 3 + 原生 DWM/GDI+ 单窗三态 UI）
; 由 tools/package_release.ps1 传入以下宏参数：
;   APP_VERSION      完整版本字符串（如 0.3.0-rc.1）
;   APP_VERSION_NUM  四段数字版本（如 0.3.0.0，用于 PE 版本资源）
;   STAGE_DIR        已汇总产物目录
;   UI_BUILD_DIR     安装向导编译产物目录（含 installer_ui.dll 与 brand*.bmp、uninstaller-sidebar.bmp）
;   ICON_FILE        应用多尺寸 .ico 图标绝对路径
;   OUT_FILE         目标安装包 .exe 输出路径

Unicode True
ManifestDPIAware true
SetCompressor /SOLID lzma
SetCompressorDictSize 32

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"
!include "nsDialogs.nsh"

!define APP_NAME "DeepSeek Harness Native"
!define APP_PUBLISHER "DeepSeek Harness Native"
!define APP_EXE "dsh_desktop.exe"
!define LEGACY_AGENT_EXE "dsh_cua_agent.exe"
!define CLI_EXE "dsh_cli.exe"
!define WORKER_EXE "dsh_ptc_worker.exe"
!define CLI_CMD "dsh.cmd"
!define UNINSTALL_EXE "Uninstall DeepSeek Harness Native.exe"
!define UNINST_REG_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\DeepSeekHarnessNative"

Name "${APP_NAME}"
OutFile "${OUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\${APP_NAME}"
InstallDirRegKey HKCU "${UNINST_REG_KEY}" "InstallLocation"
RequestExecutionLevel user
BrandingText " "

; 写入安装包 PE 版本属性（Windows 属性页「详细信息」可见）
VIProductVersion "${APP_VERSION_NUM}"
VIFileVersion "${APP_VERSION_NUM}"
VIAddVersionKey "ProductName" "${APP_NAME}"
VIAddVersionKey "FileDescription" "${APP_NAME} Installer"
VIAddVersionKey "CompanyName" "${APP_PUBLISHER}"
VIAddVersionKey "LegalCopyright" "Copyright (c) ${APP_PUBLISHER}"
VIAddVersionKey "FileVersion" "${APP_VERSION}"
VIAddVersionKey "ProductVersion" "${APP_VERSION}"

; 统一卸载向导现代字体
SetFont "Segoe UI" 9

; ---- 图标与 MUI2 配置 ----
!define MUI_ICON "${ICON_FILE}"
!define MUI_UNICON "${ICON_FILE}"
!define MUI_CUSTOMFUNCTION_GUIINIT InstallerGuiInit
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${UI_BUILD_DIR}\uninstaller-sidebar.bmp"

!include "${__FILEDIR__}\dsh_theme.nsh"
!include "${__FILEDIR__}\dsh_path.nsh"

; 安装页流：自定义欢迎卡片 -> 无缝进度覆盖层 & 原地完成态
Page custom InstallerWelcome InstallerWelcomeLeave
!define MUI_PAGE_CUSTOMFUNCTION_PRE InstallerBeforeInstall
!define MUI_PAGE_CUSTOMFUNCTION_SHOW InstallerProgressShow
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE InstallerProgressLeave
!insertmacro MUI_PAGE_INSTFILES

; 卸载页流：品牌侧栏欢迎 -> 卸载进度 -> 完成
!insertmacro MUI_UNPAGE_WELCOME
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_UNPAGE_FINISH

; 中英双语自动随系统语言切换
!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"
SetFont /LANG=${LANG_SIMPCHINESE} "Microsoft YaHei UI" 9

; ---- 本地化文案 ----
LangString STR_INSTALL_NOW ${LANG_SIMPCHINESE} "立即安装"
LangString STR_INSTALL_NOW ${LANG_ENGLISH} "Install now"
LangString STR_FINISH ${LANG_SIMPCHINESE} "完成"
LangString STR_FINISH ${LANG_ENGLISH} "Finish"
LangString STR_CHOOSE_PATH ${LANG_SIMPCHINESE} "选择安装位置"
LangString STR_CHOOSE_PATH ${LANG_ENGLISH} "Choose location"
LangString STR_BROWSE ${LANG_SIMPCHINESE} "选择"
LangString STR_BROWSE ${LANG_ENGLISH} "Browse"
LangString STR_LAUNCH_NOW ${LANG_SIMPCHINESE} "立即启动"
LangString STR_LAUNCH_NOW ${LANG_ENGLISH} "Launch now"

LangString STR_PROGRESS_PREPARE ${LANG_SIMPCHINESE} "正在准备安装… %d%%"
LangString STR_PROGRESS_PREPARE ${LANG_ENGLISH} "Preparing installation… %d%%"
LangString STR_PROGRESS_INSTALL ${LANG_SIMPCHINESE} "正在安装文件… %d%%"
LangString STR_PROGRESS_INSTALL ${LANG_ENGLISH} "Installing files… %d%%"
LangString STR_PROGRESS_FINISH ${LANG_SIMPCHINESE} "正在完成安装… %d%%"
LangString STR_PROGRESS_FINISH ${LANG_ENGLISH} "Finishing installation… %d%%"

LangString STR_UI_ERROR ${LANG_SIMPCHINESE} "无法初始化安装窗口，请关闭后重试。"
LangString STR_UI_ERROR ${LANG_ENGLISH} "The installer could not initialize its window. Close it and try again."
LangString STR_THEME_ERROR ${LANG_SIMPCHINESE} "主题参数须为 /THEME=auto、/THEME=light 或 /THEME=dark。"
LangString STR_THEME_ERROR ${LANG_ENGLISH} "Use /THEME=auto, /THEME=light or /THEME=dark."
LangString STR_ALREADY_RUNNING ${LANG_SIMPCHINESE} "${APP_NAME} 安装程序已在运行中。"
LangString STR_ALREADY_RUNNING ${LANG_ENGLISH} "Another ${APP_NAME} installer is already running."
LangString STR_APP_OCCUPIED ${LANG_SIMPCHINESE} "${APP_NAME} 正在运行且无法自动关闭，请先手动退出应用后重试。"
LangString STR_APP_OCCUPIED ${LANG_ENGLISH} "${APP_NAME} is still running and could not be closed automatically. Please quit it and retry."
LangString STR_INSTALL_FAILED ${LANG_SIMPCHINESE} "安装未完成，请关闭安装程序后重试。"
LangString STR_INSTALL_FAILED ${LANG_ENGLISH} "Installation did not finish. Close this installer and retry."
LangString STR_LAUNCH_FAILED ${LANG_SIMPCHINESE} "无法启动 ${APP_NAME}，请重试或取消勾选立即启动后关闭安装程序。"
LangString STR_LAUNCH_FAILED ${LANG_ENGLISH} "${APP_NAME} could not be launched. Retry, or clear Launch now and close."

LangString STR_PATH_INVALID ${LANG_SIMPCHINESE} "请选择本地磁盘上的完整文件夹路径，不能使用磁盘根目录、系统目录、链接目录或非法字符。"
LangString STR_PATH_INVALID ${LANG_ENGLISH} "Choose a full local folder path. Drive roots, system folders, links and invalid characters are not supported."
LangString STR_PATH_OWNERSHIP ${LANG_SIMPCHINESE} "请选择空文件夹，或 ${APP_NAME} 原来的安装目录。"
LangString STR_PATH_OWNERSHIP ${LANG_ENGLISH} "Choose an empty folder or an existing ${APP_NAME} installation folder."
LangString STR_PATH_WRITABLE ${LANG_SIMPCHINESE} "无法写入此位置，请选择当前用户可写入的文件夹（安装程序不申请管理员权限）。"
LangString STR_PATH_WRITABLE ${LANG_ENGLISH} "This location is not writable. Choose a folder available to the current user."
LangString STR_DISK_SPACE ${LANG_SIMPCHINESE} "此磁盘的可用空间不足，请选择其他位置。"
LangString STR_DISK_SPACE ${LANG_ENGLISH} "There is not enough free disk space. Choose another location."

LangString STR_UNINST_SHORTCUT ${LANG_SIMPCHINESE} "卸载 ${APP_NAME}"
LangString STR_UNINST_SHORTCUT ${LANG_ENGLISH} "Uninstall ${APP_NAME}"

; 置于 MUI_PAGE_INSTFILES 与 LangString 之后，确保 $mui.InstFilesPage 等变量已声明
!include "${__FILEDIR__}\dsh_pages.nsh"

Var UpdateWaitPid
Var UpdateRelaunch

!macro PublishInstallStage STAGE
  System::Call 'user32::SetPropW(p $HWNDPARENT, w "DshInstaller.Stage", p ${STAGE})'
!macroend

; ---- 安装器初始化：单实例互斥锁、解析主题、释放资源与 DLL、静默安装路径校验 ----
Function .onInit
  System::Call 'kernel32::CreateMutexW(p 0, i 0, w "Local\DeepSeekHarnessNativeInstallerMutex") p.r0 ?e'
  Pop $1
  ${If} $1 == 183
    MessageBox MB_OK|MB_ICONINFORMATION "$(STR_ALREADY_RUNNING)" /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}

  StrCpy $InstallerPath $INSTDIR
  StrCpy $InstallerTheme "auto"
  StrCpy $UpdateWaitPid ""
  StrCpy $UpdateRelaunch "0"
  ${GetParameters} $0
  ${GetOptions} $0 "/WAITPID=" $1
  ${IfNot} ${Errors}
    StrCpy $UpdateWaitPid $1
  ${EndIf}
  ClearErrors
  ${GetOptions} $0 "/RELAUNCH" $1
  ${IfNot} ${Errors}
    StrCpy $UpdateRelaunch "1"
  ${EndIf}
  ClearErrors
  ${GetOptions} $0 "/THEME=" $1
  ${IfNot} ${Errors}
    ${If} $1 == "light"
    ${OrIf} $1 == "dark"
    ${OrIf} $1 == "auto"
      StrCpy $InstallerTheme $1
    ${Else}
      MessageBox MB_OK|MB_ICONEXCLAMATION "$(STR_THEME_ERROR)" /SD IDOK
      SetErrorLevel 2
      Quit
    ${EndIf}
  ${EndIf}
  Call InstallerResolveTheme

  InitPluginsDir
  File "/oname=$PLUGINSDIR\brand.bmp" "${UI_BUILD_DIR}\brand.bmp"
  File "/oname=$PLUGINSDIR\brand-2x.bmp" "${UI_BUILD_DIR}\brand-2x.bmp"
  File "/oname=$PLUGINSDIR\brand-dark.bmp" "${UI_BUILD_DIR}\brand-dark.bmp"
  File "/oname=$PLUGINSDIR\brand-dark-2x.bmp" "${UI_BUILD_DIR}\brand-dark-2x.bmp"
  File "/oname=$PLUGINSDIR\installer_ui.dll" "${UI_BUILD_DIR}\installer_ui.dll"

  ${If} ${Silent}
    Call InstallerPreflight
    ${If} $InstallerError != ""
      SetErrorLevel 2
      Quit
    ${EndIf}
  ${EndIf}
FunctionEnd

; ---- 卸载器初始化：释放辅助 DLL 用于精准关闭进程与纯 Win32 PATH 清理 ----
Function un.onInit
  InitPluginsDir
  File "/oname=$PLUGINSDIR\installer_ui.dll" "${UI_BUILD_DIR}\installer_ui.dll"
FunctionEnd

; ---- 主安装流程 ----
Section "-Core"
  SetShellVarContext current
  !insertmacro PublishInstallStage 0

  ; 在线静默更新模式先优雅等待旧主进程排空退出（通过寄存器传宽串避免命令行注入，最长 15s）
  ${If} $UpdateWaitPid != ""
    StrCpy $1 $UpdateWaitPid
    System::Call '$PLUGINSDIR\installer_ui.dll::InstallerWaitProcessExit(w r1, i 15000) i.r0 ?c'
  ${EndIf}

  ; 仅终止当前目标安装目录下的旧进程；若存在无法终止的高权限占用进程则明确提示并退出
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerTerminateDirProcesses(w "$INSTDIR") i.r0 ?c'
  ${If} $0 != 0
    MessageBox MB_OK|MB_ICONEXCLAMATION "$(STR_APP_OCCUPIED)" /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}

  !insertmacro PublishInstallStage 1
  SetOutPath "$INSTDIR"
  ; 旧版沙盒/VM 代理已移除；升级安装时清理遗留可执行文件
  Delete "$INSTDIR\${LEGACY_AGENT_EXE}"
  File "${STAGE_DIR}\${APP_EXE}"
  File "${STAGE_DIR}\${CLI_EXE}"
  File "${STAGE_DIR}\${WORKER_EXE}"
  File "${STAGE_DIR}\${CLI_CMD}"
  File "${STAGE_DIR}\README.txt"
  File "${STAGE_DIR}\SHA256SUMS.txt"

  SetOutPath "$INSTDIR\icons"
  File "${STAGE_DIR}\icons\dsh-native-tray.ico"

  !insertmacro PublishInstallStage 2
  SetOutPath "$INSTDIR"
  WriteUninstaller "$INSTDIR\${UNINSTALL_EXE}"

  ; 桌面与开始菜单快捷方式（对齐原版：默认创建；CLI PATH 由应用「设置 -> 通用」统一管理）
  CreateShortCut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\$(STR_UNINST_SHORTCUT).lnk" "$INSTDIR\${UNINSTALL_EXE}" "" "$INSTDIR\${UNINSTALL_EXE}" 0

  ; 写入 Windows「已安装的应用」注册表项
  WriteRegStr HKCU "${UNINST_REG_KEY}" "DisplayName" "${APP_NAME}"
  WriteRegStr HKCU "${UNINST_REG_KEY}" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "${UNINST_REG_KEY}" "Publisher" "${APP_PUBLISHER}"
  WriteRegStr HKCU "${UNINST_REG_KEY}" "DisplayIcon" "$INSTDIR\${APP_EXE},0"
  WriteRegStr HKCU "${UNINST_REG_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINST_REG_KEY}" "UninstallString" '"$INSTDIR\${UNINSTALL_EXE}"'
  WriteRegStr HKCU "${UNINST_REG_KEY}" "QuietUninstallString" '"$INSTDIR\${UNINSTALL_EXE}" /S'
  WriteRegDWORD HKCU "${UNINST_REG_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_REG_KEY}" "NoRepair" 1

  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${UNINST_REG_KEY}" "EstimatedSize" "$0"
SectionEnd

; 静默在线更新安装完成后按 /RELAUNCH 自动拉起新版应用
Function .onInstSuccess
  ${If} ${Silent}
  ${AndIf} $UpdateRelaunch == "1"
    SetOutPath "$INSTDIR"
    Exec '"$INSTDIR\${APP_EXE}"'
  ${EndIf}
FunctionEnd

; ---- 卸载流程（仅清理程序文件、快捷方式与关联 PATH，保留 %USERPROFILE%\.dsh 用户数据） ----
Section "Uninstall"
  SetShellVarContext current
  ; 先切出安装目录，避免自身工作目录句柄阻止 RMDir 删除空目录
  SetOutPath "$TEMP"

  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerTerminateDirProcesses(w "$INSTDIR") i.r0 ?c'
  ${If} $0 != 0
    MessageBox MB_OK|MB_ICONEXCLAMATION "$(STR_APP_OCCUPIED)" /SD IDOK
    Abort
  ${EndIf}

  Delete "$DESKTOP\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\$(STR_UNINST_SHORTCUT).lnk"
  RMDir "$SMPROGRAMS\${APP_NAME}"

  Delete "$INSTDIR\${APP_EXE}"
  Delete "$INSTDIR\${LEGACY_AGENT_EXE}"
  Delete "$INSTDIR\${CLI_EXE}"
  Delete "$INSTDIR\${WORKER_EXE}"
  Delete "$INSTDIR\${CLI_CMD}"
  Delete "$INSTDIR\README.txt"
  Delete "$INSTDIR\SHA256SUMS.txt"
  Delete "$INSTDIR\${UNINSTALL_EXE}"
  Delete "$INSTDIR\icons\dsh-native-tray.ico"
  RMDir "$INSTDIR\icons"
  RMDir "$INSTDIR"

  ; 纯 Win32 API 精确清理指向当前安装目录的 dsh.cmd 与用户 PATH（零 PowerShell 依赖）
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerCleanUninstallPath(w "$INSTDIR") i.r0 ?c'

  DeleteRegKey HKCU "${UNINST_REG_KEY}"
SectionEnd
