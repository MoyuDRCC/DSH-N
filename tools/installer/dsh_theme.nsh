; DSH-N 安装向导逻辑像素布局与深浅色主题状态（配色真值统一维护于 installer_ui.cpp）
!ifndef DSH_INSTALLER_THEME_NSH
!define DSH_INSTALLER_THEME_NSH

!define INSTALLER_WINDOW_SIZE 600
!define INSTALLER_BRAND_Y 174
!define INSTALLER_BRAND_HEIGHT 196
!define INSTALLER_BUTTON_X 240
!define INSTALLER_BUTTON_Y 490
!define INSTALLER_BUTTON_WIDTH 120
!define INSTALLER_BUTTON_HEIGHT 44
!define INSTALLER_STATUS_Y 542
!define INSTALLER_STATUS_HEIGHT 42
!define INSTALLER_FONT "Microsoft YaHei UI"
!define INSTALLER_BUTTON_FONT_SIZE 16
!define INSTALLER_STATUS_FONT_SIZE 14

Var InstallerTheme
Var InstallerDark

!macro InstallerControlColors HANDLE
  ${If} $InstallerDark == 1
    SetCtlColors ${HANDLE} FFFFFF 151517
  ${Else}
    SetCtlColors ${HANDLE} 0F1115 FFFFFF
  ${EndIf}
!macroend

!macro InstallerErrorColors HANDLE
  ${If} $InstallerDark == 1
    SetCtlColors ${HANDLE} F87171 151517
  ${Else}
    SetCtlColors ${HANDLE} DC2626 FFFFFF
  ${EndIf}
!macroend

; 根据系统 AppsUseLightTheme 或命令行 /THEME= 参数解析浅/深色状态
Function InstallerResolveTheme
  ${If} $InstallerTheme == "auto"
    ClearErrors
    ReadRegDWORD $0 HKCU "Software\Microsoft\Windows\CurrentVersion\Themes\Personalize" "AppsUseLightTheme"
    ${If} ${Errors}
      StrCpy $0 1
    ${EndIf}
    ${If} $0 == 0
      StrCpy $InstallerTheme "dark"
    ${Else}
      StrCpy $InstallerTheme "light"
    ${EndIf}
  ${EndIf}
  ${If} $InstallerTheme == "dark"
    StrCpy $InstallerDark 1
  ${Else}
    StrCpy $InstallerDark 0
  ${EndIf}
FunctionEnd

!endif
