; DSH-N 自定义无边框欢迎页与进度/完成态生命周期（所有 GDI+ 渲染均收口至 installer_ui.dll）
!ifndef DSH_INSTALLER_PAGES_NSH
!define DSH_INSTALLER_PAGES_NSH

!define WM_NOTIFY_OUTER_NEXT 0x408

Var InstallerDialog
Var InstallerPhase
Var InstallerDpi
Var InstallerSize
Var InstallerImage
Var InstallerButton
Var InstallerStatus
Var InstallerFont
Var InstallerCaptionFont
Var InstallerSmallFont
Var InstallerChoose
Var InstallerEdit
Var InstallerEditFrame
Var InstallerEditFrameBitmap
Var InstallerBrowse
Var InstallerExpanded
Var InstallerMinimizeButton
Var InstallerCloseButton
Var InstallerProgressWindow

!macro InstallerPlace HWND X Y W H
  System::Call 'kernel32::MulDiv(i ${X}, i $InstallerDpi, i 96) i.r0'
  System::Call 'kernel32::MulDiv(i ${Y}, i $InstallerDpi, i 96) i.r1'
  System::Call 'kernel32::MulDiv(i ${W}, i $InstallerDpi, i 96) i.r2'
  System::Call 'kernel32::MulDiv(i ${H}, i $InstallerDpi, i 96) i.r3'
  System::Call 'user32::MoveWindow(p ${HWND}, i r0, i r1, i r2, i r3, i 1)'
!macroend

!macro InstallerPixelFont HANDLE SIZE WEIGHT
  System::Call 'kernel32::MulDiv(i -${SIZE}, i $InstallerDpi, i 96) i.r0'
  System::Call 'gdi32::CreateFontW(i r0, i 0, i 0, i 0, i ${WEIGHT}, i 0, i 0, i 0, i 1, i 0, i 0, i 5, i 0, w "${INSTALLER_FONT}") p.s'
  Pop ${HANDLE}
!macroend

; 窗口初始化：居中定位 600x600 逻辑像素卡片并启用 DWM 原生圆角与阴影
Function InstallerGuiInit
  HideWindow
  System::Call 'user32::SetWindowLongW(p $HWNDPARENT, i -16, i 0x800A0000)'
  System::Call 'user32::GetDC(p $HWNDPARENT) p.r0'
  System::Call 'gdi32::GetDeviceCaps(p r0, i 88) i.s'
  Pop $InstallerDpi
  System::Call 'user32::ReleaseDC(p $HWNDPARENT, p r0)'
  System::Call 'kernel32::MulDiv(i ${INSTALLER_WINDOW_SIZE}, i $InstallerDpi, i 96) i.s'
  Pop $InstallerSize
  System::Call 'user32::GetSystemMetrics(i 0) i.r0'
  System::Call 'user32::GetSystemMetrics(i 1) i.r1'
  IntOp $0 $0 - $InstallerSize
  IntOp $0 $0 / 2
  IntOp $1 $1 - $InstallerSize
  IntOp $1 $1 / 2
  System::Call 'user32::SetWindowPos(p $HWNDPARENT, p 0, i r0, i r1, i $InstallerSize, i $InstallerSize, i 0x34)'
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerApplyFrame(p $HWNDPARENT) i.r0 ?c'
  ${If} $0 < 0
    MessageBox MB_OK|MB_ICONSTOP "$(STR_UI_ERROR)"
    SetErrorLevel 2
    Quit
  ${EndIf}
  GetDlgItem $0 $HWNDPARENT 1
  ShowWindow $0 0
  GetDlgItem $0 $HWNDPARENT 2
  ShowWindow $0 0
  GetDlgItem $0 $HWNDPARENT 3
  ShowWindow $0 0
  GetDlgItem $0 $HWNDPARENT 1028
  ShowWindow $0 0
  GetDlgItem $0 $HWNDPARENT 1256
  ShowWindow $0 0
FunctionEnd

Function InstallerWelcome
  StrCpy $InstallerPhase "welcome"
  nsDialogs::Create 1018
  Pop $InstallerDialog
  ${If} $InstallerDialog == error
    Abort
  ${EndIf}
  !insertmacro InstallerPlace $InstallerDialog 0 0 ${INSTALLER_WINDOW_SIZE} ${INSTALLER_WINDOW_SIZE}
  !insertmacro InstallerControlColors $HWNDPARENT
  !insertmacro InstallerControlColors $InstallerDialog
  !insertmacro InstallerPixelFont $InstallerFont ${INSTALLER_BUTTON_FONT_SIZE} 500
  !insertmacro InstallerPixelFont $InstallerCaptionFont ${INSTALLER_BUTTON_FONT_SIZE} 400
  !insertmacro InstallerPixelFont $InstallerSmallFont ${INSTALLER_STATUS_FONT_SIZE} 400

  ; 顶部标题拖拽区与右上角自定义最小化/关闭按钮
  ${NSD_CreateLabel} 0 0 0 0 ""
  Pop $4
  !insertmacro InstallerPlace $4 0 0 504 48
  ${NSD_AddStyle} $4 ${SS_NOTIFY}
  ${NSD_OnClick} $4 InstallerDrag
  !insertmacro InstallerControlColors $4

  ${NSD_CreateButton} 0 0 0 0 "−"
  Pop $InstallerMinimizeButton
  !insertmacro InstallerPlace $InstallerMinimizeButton 504 8 40 32
  ${NSD_OnClick} $InstallerMinimizeButton InstallerMinimize
  ${NSD_OnNotify} $InstallerMinimizeButton InstallerPaintButton

  ${NSD_CreateButton} 0 0 0 0 "×"
  Pop $InstallerCloseButton
  !insertmacro InstallerPlace $InstallerCloseButton 548 8 40 32
  ${NSD_OnClick} $InstallerCloseButton InstallerClose
  ${NSD_OnNotify} $InstallerCloseButton InstallerPaintButton

  ; 居中品牌视觉横幅（自动按系统主题与 DPI 选用 1x/2x）
  ${NSD_CreateBitmap} 0 0 0 0 ""
  Pop $4
  !insertmacro InstallerPlace $4 0 ${INSTALLER_BRAND_Y} ${INSTALLER_WINDOW_SIZE} ${INSTALLER_BRAND_HEIGHT}
  StrCpy $5 "brand"
  ${If} $InstallerDark == 1
    StrCpy $5 "brand-dark"
  ${EndIf}
  ${If} $InstallerDpi <= 96
    ${NSD_SetStretchedImage} $4 "$PLUGINSDIR\$5.bmp" $InstallerImage
  ${Else}
    ${NSD_SetStretchedImage} $4 "$PLUGINSDIR\$5-2x.bmp" $InstallerImage
  ${EndIf}

  ; 路径校验错误提示区（底部居中）
  ${NSD_CreateLabel} 0 0 0 0 ""
  Pop $InstallerStatus
  !insertmacro InstallerPlace $InstallerStatus 48 ${INSTALLER_STATUS_Y} 504 ${INSTALLER_STATUS_HEIGHT}
  ${NSD_AddStyle} $InstallerStatus ${SS_CENTER}
  SendMessage $InstallerStatus ${WM_SETFONT} $InstallerSmallFont 1
  !insertmacro InstallerErrorColors $InstallerStatus

  ; 折叠式「选择安装位置」与展开后的圆角输入框 + 「选择」浏览按钮
  ${NSD_CreateButton} 0 0 0 0 "$(STR_CHOOSE_PATH)"
  Pop $InstallerChoose
  !insertmacro InstallerPlace $InstallerChoose 232 438 136 28
  ${NSD_OnClick} $InstallerChoose InstallerExpandPath
  ${NSD_OnNotify} $InstallerChoose InstallerPaintButton

  ${NSD_CreateBitmap} 0 0 0 0 ""
  Pop $InstallerEditFrame
  !insertmacro InstallerPlace $InstallerEditFrame 64 434 384 34
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerCreateEditFrameBitmap(i $InstallerDark, i $InstallerDpi, i 384, i 34) p.s ?c'
  Pop $InstallerEditFrameBitmap
  SendMessage $InstallerEditFrame ${STM_SETIMAGE} ${IMAGE_BITMAP} $InstallerEditFrameBitmap

  ${NSD_CreateText} 0 0 0 0 "$InstallerPath"
  Pop $InstallerEdit
  System::Call 'user32::GetWindowLongW(p $InstallerEdit, i -16) i.r0'
  IntOp $0 $0 & 0xFF7FFFFF
  System::Call 'user32::SetWindowLongW(p $InstallerEdit, i -16, i r0)'
  System::Call 'user32::GetWindowLongW(p $InstallerEdit, i -20) i.r0'
  IntOp $0 $0 & 0xFFFFFDFF
  System::Call 'user32::SetWindowLongW(p $InstallerEdit, i -20, i r0)'
  SendMessage $InstallerEdit ${WM_SETFONT} $InstallerSmallFont 1
  ; 将无边框单行输入框垂直居中嵌入圆角边框内
  System::Call 'user32::GetDC(p $InstallerEdit) p.r4'
  System::Call 'gdi32::SelectObject(p r4, p $InstallerSmallFont) p.r5'
  System::Alloc 60
  Pop $6
  System::Call 'gdi32::GetTextMetricsW(p r4, p r6)'
  System::Call '*$6(i .r7)'
  System::Free $6
  System::Call 'gdi32::SelectObject(p r4, p r5)'
  System::Call 'user32::ReleaseDC(p $InstallerEdit, p r4)'
  System::Call 'kernel32::MulDiv(i 76, i $InstallerDpi, i 96) i.r0'
  System::Call 'kernel32::MulDiv(i 434, i $InstallerDpi, i 96) i.r1'
  System::Call 'kernel32::MulDiv(i 360, i $InstallerDpi, i 96) i.r2'
  System::Call 'kernel32::MulDiv(i 34, i $InstallerDpi, i 96) i.r3'
  IntOp $3 $3 - $7
  IntOp $3 $3 / 2
  IntOp $1 $1 + $3
  System::Call 'user32::MoveWindow(p $InstallerEdit, i r0, i r1, i r2, i r7, i 1)'
  System::Call 'user32::SetWindowPos(p $InstallerEdit, p 0, i 0, i 0, i 0, i 0, i 0x33)'
  SendMessage $InstallerEdit ${EM_SETLIMITTEXT} 180 0
  !insertmacro InstallerControlColors $InstallerEdit
  ${NSD_OnChange} $InstallerEdit InstallerPathChanged

  ${NSD_CreateButton} 0 0 0 0 "$(STR_BROWSE)"
  Pop $InstallerBrowse
  !insertmacro InstallerPlace $InstallerBrowse 456 434 80 34
  ${NSD_OnClick} $InstallerBrowse InstallerBrowsePath
  ${NSD_OnNotify} $InstallerBrowse InstallerPaintButton

  ; 底部主操作按钮「立即安装」
  ${NSD_CreateButton} 0 0 0 0 "$(STR_INSTALL_NOW)"
  Pop $InstallerButton
  !insertmacro InstallerPlace $InstallerButton ${INSTALLER_BUTTON_X} ${INSTALLER_BUTTON_Y} ${INSTALLER_BUTTON_WIDTH} ${INSTALLER_BUTTON_HEIGHT}
  SendMessage $InstallerButton ${WM_SETFONT} $InstallerFont 1
  ${NSD_OnClick} $InstallerButton InstallerStart
  ${NSD_OnNotify} $InstallerButton InstallerPaintButton

  Call InstallerRenderWelcome
  ShowWindow $InstallerDialog 5
  ShowWindow $HWNDPARENT 5
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerPresentWelcome(p $HWNDPARENT) i.r0 ?c'
  nsDialogs::Show

  ${NSD_KillTimer} InstallerValidateEditedPath
  ${NSD_FreeImage} $InstallerImage
  ${NSD_FreeImage} $InstallerEditFrameBitmap
  System::Call 'gdi32::DeleteObject(p $InstallerFont)'
  System::Call 'gdi32::DeleteObject(p $InstallerCaptionFont)'
  System::Call 'gdi32::DeleteObject(p $InstallerSmallFont)'
FunctionEnd

Function InstallerRenderWelcome
  ShowWindow $InstallerChoose 0
  ShowWindow $InstallerEdit 0
  ShowWindow $InstallerEditFrame 0
  ShowWindow $InstallerBrowse 0
  ShowWindow $InstallerStatus 0
  ${If} $InstallerExpanded == 1
    ShowWindow $InstallerEditFrame 5
    ShowWindow $InstallerEdit 5
    ShowWindow $InstallerBrowse 5
  ${Else}
    ShowWindow $InstallerChoose 5
  ${EndIf}
FunctionEnd

Function InstallerUpdateStatus
  ShowWindow $InstallerStatus 0
  ${NSD_SetText} $InstallerStatus "$InstallerError"
  ${If} $InstallerError != ""
    ShowWindow $InstallerStatus 5
  ${EndIf}
FunctionEnd

Function InstallerStart
  Pop $0
  SendMessage $HWNDPARENT ${WM_NOTIFY_OUTER_NEXT} 1 0
FunctionEnd

Function InstallerWelcomeLeave
  ${NSD_GetText} $InstallerEdit $InstallerPath
  Call InstallerPreflight
  ${If} $InstallerError != ""
    StrCpy $InstallerExpanded 1
    Call InstallerRenderWelcome
    Call InstallerUpdateStatus
    Abort
  ${EndIf}
FunctionEnd

Function InstallerExpandPath
  Pop $0
  StrCpy $InstallerExpanded 1
  Call InstallerRenderWelcome
  SendMessage $InstallerEdit ${EM_SETSEL} 0 0
  System::Call 'user32::SetFocus(p $InstallerEdit)'
FunctionEnd

Function InstallerPathChanged
  Pop $0
  ${NSD_CreateTimer} InstallerValidateEditedPath 450
FunctionEnd

Function InstallerValidateEditedPath
  ${NSD_KillTimer} InstallerValidateEditedPath
  ${If} $InstallerPhase != "welcome"
    Return
  ${EndIf}
  ${NSD_GetText} $InstallerEdit $InstallerPath
  Call InstallerValidatePath
  Call InstallerUpdateStatus
FunctionEnd

Function InstallerBrowsePath
  Pop $0
  nsDialogs::SelectFolderDialog "$(STR_CHOOSE_PATH)" "$InstallerPath"
  Pop $0
  ${If} $0 != "error"
    ${NSD_SetText} $InstallerEdit "$0"
    Call InstallerValidateEditedPath
  ${EndIf}
FunctionEnd

Function InstallerDrag
  Pop $0
  System::Call 'user32::ReleaseCapture()'
  SendMessage $HWNDPARENT ${WM_NCLBUTTONDOWN} 2 0
FunctionEnd

Function InstallerMinimize
  Pop $0
  ShowWindow $HWNDPARENT 6
FunctionEnd

Function InstallerClose
  Pop $0
  System::Call 'user32::PostMessageW(p $HWNDPARENT, i ${WM_CLOSE}, p 0, p 0)'
FunctionEnd

; 欢迎页按钮统一委托至 installer_ui.dll 执行 GDI+ 自绘
Function InstallerPaintButton
  Pop $R0
  Pop $R1
  Pop $R2
  ${If} $R1 != -12
    Return
  ${EndIf}
  StrCpy $R3 1
  StrCpy $R4 $InstallerCaptionFont
  ${If} $R0 == $InstallerButton
    StrCpy $R3 0
    StrCpy $R4 $InstallerFont
  ${ElseIf} $R0 == $InstallerBrowse
    StrCpy $R3 2
    StrCpy $R4 $InstallerSmallFont
  ${ElseIf} $R0 == $InstallerChoose
    StrCpy $R4 $InstallerSmallFont
  ${EndIf}
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerDrawWelcomeButton(p R2, i R3, i $InstallerDark, i $InstallerDpi, p R4) i.R0 ?c'
  ${NSD_Return} $R0
FunctionEnd

; ---- 安装进度页与原地完成态生命周期 ----
Function InstallerBeforeInstall
  SetAutoClose true
  Call InstallerPreflight
  ${If} $InstallerError != ""
    MessageBox MB_OK|MB_ICONEXCLAMATION "$InstallerError" /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}
FunctionEnd

Function InstallerProgressShow
  StrCpy $InstallerPhase "installing"
  ShowWindow $mui.InstFilesPage 0
  StrCpy $1 "$PLUGINSDIR\brand-2x.bmp"
  ${If} $InstallerDark == 1
    StrCpy $1 "$PLUGINSDIR\brand-dark-2x.bmp"
  ${EndIf}
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerShowProgress(p $HWNDPARENT, p $mui.InstFilesPage.ProgressBar, i $InstallerDark, i $InstallerDpi, w r1, w "$(STR_PROGRESS_PREPARE)", w "$(STR_PROGRESS_INSTALL)", w "$(STR_PROGRESS_FINISH)") p.s ?c'
  Pop $InstallerProgressWindow
  ${If} $InstallerProgressWindow == 0
    MessageBox MB_OK|MB_ICONSTOP "$(STR_UI_ERROR)"
    SetErrorLevel 2
    Quit
  ${EndIf}
  ShowWindow $HWNDPARENT 5
FunctionEnd

Function InstallerProgressLeave
  IfAbort failed
  ${If} $InstallerPhase == "installing"
    System::Call '$PLUGINSDIR\installer_ui.dll::InstallerFinishProgress(p $InstallerProgressWindow, w "$(STR_FINISH)", w "$(STR_LAUNCH_NOW)") i.r0 ?c'
    ${If} $0 == 0
      MessageBox MB_OK|MB_ICONSTOP "$(STR_UI_ERROR)"
      SetErrorLevel 2
      Quit
    ${EndIf}
    StrCpy $InstallerPhase "success"
    Abort
  ${EndIf}
  System::Call '$PLUGINSDIR\installer_ui.dll::InstallerTakeFinishChoice(p $InstallerProgressWindow) i.r0 ?c'
  ${If} $0 < 0
    Abort
  ${EndIf}
  HideWindow
  ${If} $0 == 1
    ClearErrors
    Exec '"$INSTDIR\${APP_EXE}"'
    ${If} ${Errors}
      ShowWindow $HWNDPARENT 5
      MessageBox MB_OK|MB_ICONEXCLAMATION "$(STR_LAUNCH_FAILED)"
      Abort
    ${EndIf}
  ${EndIf}
  Return
failed:
FunctionEnd

Function .onInstFailed
  MessageBox MB_OK|MB_ICONEXCLAMATION "$(STR_INSTALL_FAILED)" /SD IDOK
  SetErrorLevel 2
  Quit
FunctionEnd

!endif
