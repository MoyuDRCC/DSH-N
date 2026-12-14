; 安装路径合法性、归属权、可写性与磁盘空间前置校验（对齐原版 DSH 安全规则）
!ifndef DSH_INSTALLER_PATH_NSH
!define DSH_INSTALLER_PATH_NSH

Var InstallerPath
Var InstallerError

; 校验本地磁盘完整文件夹路径：拦截盘符根目录、非法字符、保留设备名、系统目录及符号链接
Function InstallerValidatePath
  StrCpy $InstallerError "$(STR_PATH_INVALID)"
  StrLen $0 $InstallerPath
  ${If} $0 < 4
  ${OrIf} $0 > 180
    Return
  ${EndIf}

  StrCpy $0 $InstallerPath 2 1
  ${If} $0 != ":\"
    Return
  ${EndIf}

  StrCpy $0 $InstallerPath 3
  System::Call 'kernel32::GetDriveTypeW(w r0) i.r1'
  ${If} $1 != 3
    Return
  ${EndIf}

  ; 过滤路径中的非法字符
  StrCpy $1 3
  ${Do}
    StrCpy $0 $InstallerPath 1 $1
    ${If} $0 == ""
      ${ExitDo}
    ${EndIf}
    ${If} $0 == ':'
    ${OrIf} $0 == '*'
    ${OrIf} $0 == '?'
    ${OrIf} $0 == '"'
    ${OrIf} $0 == '<'
    ${OrIf} $0 == '>'
    ${OrIf} $0 == '|'
    ${OrIf} $0 == '/'
    ${OrIf} $0 == '$\r'
    ${OrIf} $0 == '$\n'
    ${OrIf} $0 == '$\t'
      Return
    ${EndIf}
    IntOp $1 $1 + 1
  ${Loop}

  ; 逐级检查保留设备名、重解析点与系统目录
  StrCpy $2 $InstallerPath
  ${Do}
    StrLen $0 $2
    ${If} $0 <= 3
      ${ExitDo}
    ${EndIf}
    ${GetFileName} $2 $3
    StrCpy $0 $3 1 -1
    ${If} $3 == ""
    ${OrIf} $0 == "."
    ${OrIf} $0 == " "
      Return
    ${EndIf}

    StrCpy $5 ""
    StrCpy $6 0
    ${Do}
      StrCpy $0 $3 1 $6
      ${If} $0 == ""
      ${OrIf} $0 == "."
        ${ExitDo}
      ${EndIf}
      StrCpy $5 "$5$0"
      IntOp $6 $6 + 1
    ${Loop}
    ${If} $5 == "CON"
    ${OrIf} $5 == "PRN"
    ${OrIf} $5 == "AUX"
    ${OrIf} $5 == "NUL"
      Return
    ${EndIf}
    StrCpy $0 $5 3
    ${If} $0 == "COM"
    ${OrIf} $0 == "LPT"
      StrLen $0 $5
      StrCpy $5 $5 1 3
      ${If} $0 == 4
      ${AndIf} $5 >= 1
      ${AndIf} $5 <= 9
        Return
      ${EndIf}
    ${EndIf}

    ; 拦截重解析点（0x400）及已有普通文件
    System::Call 'kernel32::GetFileAttributesW(w r2) i.r0'
    ${If} $0 != -1
      IntOp $1 $0 & 0x400
      IntOp $0 $0 & 0x10
      ${If} $1 != 0
      ${OrIf} $0 == 0
        Return
      ${EndIf}
    ${EndIf}

    ${If} $2 == $WINDIR
    ${OrIf} $2 == $PROGRAMFILES32
    ${OrIf} $2 == $PROGRAMFILES64
    ${OrIf} $2 == $PROFILE
    ${OrIf} $2 == $LOCALAPPDATA
      ${If} $2 == $WINDIR
      ${OrIf} $2 == $PROGRAMFILES32
      ${OrIf} $2 == $PROGRAMFILES64
      ${OrIf} $2 == $InstallerPath
        Return
      ${EndIf}
    ${EndIf}

    ${GetParent} $2 $2
  ${Loop}

  System::Call 'kernel32::GetFullPathNameW(w "$InstallerPath", i ${NSIS_MAX_STRLEN}, w .r4, p 0) i.r0'
  ${If} $0 < 4
  ${OrIf} $0 >= ${NSIS_MAX_STRLEN}
    Return
  ${EndIf}
  StrCpy $InstallerPath $4
  StrCpy $InstallerError ""
FunctionEnd

; 完整前置检查：合法性 -> 全新安装须空目录（覆盖已有 DSH-N 目录放行）-> 当前用户可写 -> 磁盘空间 (>= 128 MB)
Function InstallerPreflight
  Call InstallerValidatePath
  ${If} $InstallerError != ""
    Return
  ${EndIf}

  StrCpy $INSTDIR $InstallerPath
  ${IfNot} ${FileExists} "$INSTDIR\${APP_EXE}"
    FindFirst $0 $1 "$INSTDIR\*.*"
    ${DoWhile} $1 != ""
      ${If} $1 != "."
      ${AndIf} $1 != ".."
        FindClose $0
        StrCpy $InstallerError "$(STR_PATH_OWNERSHIP)"
        Return
      ${EndIf}
      FindNext $0 $1
    ${Loop}
    FindClose $0
  ${EndIf}

  ; 向上定位最近已存在的父目录并探测当前用户写权限
  StrCpy $2 $INSTDIR
  ${Do}
    System::Call 'kernel32::GetFileAttributesW(w r2) i.r0'
    ${If} $0 != -1
      ${ExitDo}
    ${EndIf}
    ${GetParent} $2 $2
  ${Loop}

  System::Call 'kernel32::GetTempFileNameW(w r2, w "DSH", i 0, w .r3) i.r0'
  ${If} $0 == 0
    StrCpy $InstallerError "$(STR_PATH_WRITABLE)"
    Return
  ${EndIf}
  System::Call 'kernel32::DeleteFileW(w r3)'

  System::Call 'kernel32::GetDiskFreeSpaceExW(w r2, *l .r0, p 0, p 0) i.r1'
  ${If} $1 == 0
    StrCpy $InstallerError "$(STR_PATH_WRITABLE)"
    Return
  ${EndIf}
  System::Int64Op $0 < 134217728
  Pop $0
  ${If} $0 != 0
    StrCpy $InstallerError "$(STR_DISK_SPACE)"
  ${EndIf}
FunctionEnd

!endif
