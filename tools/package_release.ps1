<#
.SYNOPSIS
  构建并打包 DSH-N Windows 64 位发行版：
  - 带图形安装向导的 NSIS 安装包：dist/DSH-N-Setup-<ver>-win64.exe
  - 绿色便携压缩包：dist/DSH-N-win64-<ver>.zip
.EXAMPLE
  pwsh -File tools/package_release.ps1
  pwsh -File tools/package_release.ps1 -SkipBuild
  pwsh -File tools/package_release.ps1 -NoZip
#>
param(
  [switch]$SkipBuild,
  [switch]$SkipSmoke,
  [switch]$NoInstaller,
  [switch]$NoZip,
  [string]$Version = "",
  [string]$Channel = "",
  [string]$BuildDir = "",
  [string]$VcVarsPath = "",
  [string]$MakeNsisPath = ""
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
  $PresetBuildDir = Join-Path $RepoRoot "build\win-x64\release"
  $BuildDir = if (Test-Path (Join-Path $PresetBuildDir "CMakeCache.txt")) { $PresetBuildDir } else { Join-Path $RepoRoot "build" }
}
$DistRoot = Join-Path $RepoRoot "dist"
$Utf8NoBom = [System.Text.UTF8Encoding]::new($false)

if ([string]::IsNullOrWhiteSpace($Version)) {
  # 默认从 CMakeLists.txt 读取与主程序一致的版本号（如 0.3.0-alpha.1）
  $cmakeText = Get-Content -Path (Join-Path $RepoRoot "CMakeLists.txt") -Raw -Encoding UTF8
  if ($cmakeText -match 'project\s*\(\s*dsh_native\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
    $baseVer = $Matches[1]
    $preVer = if ($cmakeText -match 'set\s*\(\s*DSH_APP_VERSION_PRERELEASE\s+"([^"]*)"\s*\)') { $Matches[1] } else { "" }
    $Version = if (-not [string]::IsNullOrWhiteSpace($preVer)) { "$baseVer-$preVer" } else { $baseVer }
  } else {
    $gitHash = (& git -C $RepoRoot rev-parse --short HEAD 2>$null)
    $stamp = Get-Date -Format "yyyyMMdd"
    $Version = if ($gitHash) { "$stamp-$gitHash" } else { $stamp }
  }
}
$Version = $Version.TrimStart('v', 'V')

$StageName = "DSH-N-win64-$Version"
$StageDir = Join-Path $DistRoot $StageName
$ZipPath = Join-Path $DistRoot "$StageName.zip"
$SetupPath = Join-Path $DistRoot "DSH-N-Setup-$Version-win64.exe"

function Write-Utf8NoBom([string]$Path, [string]$Text) {
  [System.IO.File]::WriteAllText($Path, $Text, $Utf8NoBom)
}

function Find-VcVars([string]$BatName = "vcvars64.bat") {
  if (-not [string]::IsNullOrWhiteSpace($VcVarsPath) -and (Test-Path $VcVarsPath)) {
    if ($BatName -eq "vcvars64.bat") { return $VcVarsPath }
    $sibling = Join-Path (Split-Path $VcVarsPath -Parent) $BatName
    if (Test-Path $sibling) { return $sibling }
  }
  if ($BatName -eq "vcvars64.bat" -and -not [string]::IsNullOrWhiteSpace($env:VS_VCVARS64) -and (Test-Path $env:VS_VCVARS64)) {
    return $env:VS_VCVARS64
  }

  # 优先通过官方 vswhere.exe 动态定位任意盘符、任意版本的 Visual Studio
  $pf86 = ${env:ProgramFiles(x86)}
  if ($pf86) {
    $vswhere = Join-Path $pf86 "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
      $vsRoot = & $vswhere -latest -prerelease -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -property installationPath 2>$null | Select-Object -First 1
      if ($vsRoot) {
        $cand = Join-Path $vsRoot "VC\Auxiliary\Build\$BatName"
        if (Test-Path $cand) { return $cand }
      }
    }
  }

  # 回退扫描系统环境变量 ProgramFiles 目录下的 Visual Studio 安装路径
  foreach ($pf in @($env:ProgramFiles, $pf86)) {
    if (-not $pf) { continue }
    $vsBase = Join-Path $pf "Microsoft Visual Studio"
    if (Test-Path $vsBase) {
      $found = Get-ChildItem $vsBase -Depth 4 -Filter $BatName -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
      if ($found) { return $found.FullName }
    }
  }
  throw "未找到 Visual Studio $BatName，请先安装 MSVC C++ 工具集或通过 -VcVarsPath 指定路径。"
}

function Build-InstallerUiAssets([string]$UiOutDir) {
  New-Item -ItemType Directory -Path $UiOutDir -Force | Out-Null
  $uiSource = Join-Path $RepoRoot "tools\installer\installer_ui.cpp"
  $uiDll = Join-Path $UiOutDir "installer_ui.dll"
  $uiObj = Join-Path $UiOutDir "installer_ui.obj"
  $uiLib = Join-Path $UiOutDir "installer_ui.lib"
  $vcvars32 = Find-VcVars "vcvars32.bat"

  # NSIS 3 安装器主体为 x86 Unicode，辅助 UI DLL 须编译为 x86（中间产物统一落在 build\installer-ui）
  $clCmd = "call `"$vcvars32`" >nul && cl /nologo /std:c++17 /LD /MT /O1 /W4 /WX /EHsc /utf-8 `"$uiSource`" /Fo`"$uiObj`" /link /OUT:`"$uiDll`" /IMPLIB:`"$uiLib`" user32.lib gdi32.lib comctl32.lib dwmapi.lib gdiplus.lib advapi32.lib"
  & cmd.exe /d /c $clCmd
  if ($LASTEXITCODE -ne 0 -or -not (Test-Path $uiDll)) {
    throw "编译安装向导原生 UI 模块 installer_ui.dll 失败 (exit=$LASTEXITCODE)"
  }

  # 将 res/installer/*.png 转为 NSIS 原生支持的 24-bit BMP
  Add-Type -AssemblyName System.Drawing
  $assetRoot = Join-Path $RepoRoot "res\installer"
  foreach ($name in @("brand", "brand-2x", "brand-dark", "brand-dark-2x", "uninstaller-sidebar")) {
    $png = Join-Path $assetRoot "$name.png"
    if (-not (Test-Path $png)) { throw "缺少安装向导视觉资源: $png（可运行 python tools/installer/generate_assets.py 生成）" }
    $img = [Drawing.Image]::FromFile($png)
    try {
      $bmp = [Drawing.Bitmap]::new($img.Width, $img.Height, [Drawing.Imaging.PixelFormat]::Format24bppRgb)
      try {
        $g = [Drawing.Graphics]::FromImage($bmp)
        try {
          $bg = if ($name -like "*dark*") { [Drawing.Color]::FromArgb(21, 21, 23) } else { [Drawing.Color]::White }
          $g.Clear($bg)
          $g.DrawImage($img, 0, 0, $img.Width, $img.Height)
        } finally { $g.Dispose() }
        $bmp.Save((Join-Path $UiOutDir "$name.bmp"), [Drawing.Imaging.ImageFormat]::Bmp)
      } finally { $bmp.Dispose() }
    } finally { $img.Dispose() }
  }
}

function Find-MakeNsis {
  if (-not [string]::IsNullOrWhiteSpace($MakeNsisPath) -and (Test-Path $MakeNsisPath)) { return $MakeNsisPath }
  if (-not [string]::IsNullOrWhiteSpace($env:MAKENSIS_EXE) -and (Test-Path $env:MAKENSIS_EXE)) { return $env:MAKENSIS_EXE }

  $cmd = Get-Command makensis.exe -ErrorAction SilentlyContinue
  if ($cmd) { return $cmd.Source }

  # 查询 NSIS 注册表安装路径（适配任意安装盘符）
  foreach ($rk in @("HKLM:\SOFTWARE\WOW6432Node\NSIS", "HKLM:\SOFTWARE\NSIS", "HKCU:\SOFTWARE\NSIS")) {
    if (Test-Path $rk) {
      $dir = (Get-ItemProperty -Path $rk -ErrorAction SilentlyContinue).'(default)'
      if ($dir) {
        $exe = Join-Path $dir "makensis.exe"
        if (Test-Path $exe) { return $exe }
      }
    }
  }

  foreach ($pf in @(${env:ProgramFiles(x86)}, $env:ProgramFiles)) {
    if (-not $pf) { continue }
    $exe = Join-Path $pf "NSIS\makensis.exe"
    if (Test-Path $exe) { return $exe }
  }

  if ($env:LOCALAPPDATA) {
    $ebCache = Join-Path $env:LOCALAPPDATA "electron-builder\Cache\nsis"
    if (Test-Path $ebCache) {
      $found = Get-ChildItem $ebCache -Recurse -Filter "makensis.exe" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -notmatch "\\Bin\\makensis\.exe$" } |
        Select-Object -First 1
      if ($found) { return $found.FullName }
    }
  }
  return $null
}

if (-not $SkipBuild) {
  $vcvars = Find-VcVars "vcvars64.bat"
  Write-Host "[1/5] 使用 MSVC 构建 dsh_desktop、dsh_cua_agent 与 dsh_cli..."
  & cmd.exe /c "call `"$vcvars`" >nul && cmake --build `"$BuildDir`" --target dsh_desktop dsh_cua_agent dsh_cli -j 8"
  if ($LASTEXITCODE -ne 0) { throw "CMake 构建失败 (exit=$LASTEXITCODE)" }
} else {
  Write-Host "[1/5] 跳过构建，使用现有编译产物..."
}

$AppExe = Join-Path $BuildDir "src\app_desktop\dsh_desktop.exe"
$AgentExe = Join-Path $BuildDir "src\app_desktop\dsh_cua_agent.exe"
$CliExe = Join-Path $BuildDir "src\app_cli\dsh_cli.exe"
$TrayIco = Join-Path $RepoRoot "res\icons\dsh-native-tray.ico"
$AppIco = Join-Path $RepoRoot "res\icons\dsh-native.ico"
$NsiScript = Join-Path $RepoRoot "tools\installer\dsh_setup.nsi"

foreach ($req in @($AppExe, $AgentExe, $CliExe, $TrayIco, $AppIco)) {
  if (-not (Test-Path $req)) { throw "缺少打包必需文件: $req" }
}

Write-Host "[2/5] 组装发行目录: $StageDir"
if (Test-Path $StageDir) { Remove-Item $StageDir -Recurse -Force }
if (Test-Path $ZipPath) { Remove-Item $ZipPath -Force }
if (Test-Path $SetupPath) { Remove-Item $SetupPath -Force }
New-Item -ItemType Directory -Path (Join-Path $StageDir "icons") -Force | Out-Null

Copy-Item $AppExe -Destination (Join-Path $StageDir "dsh_desktop.exe")
Copy-Item $AgentExe -Destination (Join-Path $StageDir "dsh_cua_agent.exe")
Copy-Item $CliExe -Destination (Join-Path $StageDir "dsh_cli.exe")
Copy-Item $TrayIco -Destination (Join-Path $StageDir "icons\dsh-native-tray.ico")
Write-Utf8NoBom (Join-Path $StageDir "dsh.cmd") "@echo off`r`n`"%~dp0dsh_cli.exe`" %*`r`n"

$readme = @"
DeepSeek Harness Native (DSH-N) $Version — Windows x64
======================================================

文件清单：
- dsh_desktop.exe        主桌面端程序（原生 C++20，零 Electron/Node 依赖）
- dsh_cua_agent.exe      Computer Use 隔离沙盒/远程 Windows 桌面代理
- dsh_cli.exe / dsh.cmd  无头 CLI、SDK/ACP 服务与原生插件打包工具
- icons\                 系统托盘多 DPI 图标资源

快速说明：
1. 直接启动 dsh_desktop.exe；用户数据默认保存在 %USERPROFILE%\.dsh\。
2. 可在「设置 -> 通用 -> 命令行工具 (dsh)」一键将 dsh 命令安装到用户 PATH，或在终端直接运行 dsh.cmd。
3. Computer Use 默认采用本机防抢占模式（UI Automation 优先 + 物理键鼠自动礼让暂停 + 置顶悬浮监控窗）。
4. 如需在隔离桌面运行，可在「插件 -> Computer Use」手动开启隔离沙盒（支持 Windows Sandbox 或将 dsh_cua_agent.exe 拷贝至 Hyper-V VM / 远程 Windows 中按页面配对命令运行）。
5. 若发生异常崩溃，诊断转储会自动保存至 %USERPROFILE%\.dsh\crashes\（最多保留 5 份）。
"@
Write-Utf8NoBom (Join-Path $StageDir "README.txt") $readme

# 生成无 BOM UTF-8 SHA-256 校验清单（兼容 sha256sum -c）
$hashLines = @()
foreach ($rel in @("dsh_desktop.exe", "dsh_cua_agent.exe", "dsh_cli.exe", "dsh.cmd", "icons\dsh-native-tray.ico", "README.txt")) {
  $fp = Join-Path $StageDir $rel
  $h = (Get-FileHash -Path $fp -Algorithm SHA256).Hash.ToLowerInvariant()
  $hashLines += "$h  $($rel -replace '\\','/')"
}
Write-Utf8NoBom (Join-Path $StageDir "SHA256SUMS.txt") (($hashLines -join "`n") + "`n")

if (-not $SkipSmoke) {
  Write-Host "[3/5] 校验打包产物可执行性与烟雾启动..."
  $agentVer = & (Join-Path $StageDir "dsh_cua_agent.exe") --version
  if ($LASTEXITCODE -ne 0) { throw "dsh_cua_agent.exe --version 校验失败 (exit=$LASTEXITCODE)" }
  Write-Host "  agent: $agentVer"

  $null = & (Join-Path $StageDir "dsh_cli.exe") --help
  if ($LASTEXITCODE -ne 0) { throw "dsh_cli.exe --help 校验失败 (exit=$LASTEXITCODE)" }
  Write-Host "  cli  : dsh_cli.exe --help OK"

  $tmpHome = Join-Path $env:TEMP ("dsh_pkg_smoke_" + [guid]::NewGuid().ToString("N").Substring(0, 8))
  try {
    & (Join-Path $StageDir "dsh_desktop.exe") --smoke-exit --dsh-home $tmpHome
    if ($LASTEXITCODE -ne 0) { throw "dsh_desktop.exe --smoke-exit 校验失败 (exit=$LASTEXITCODE)" }
  } finally {
    if (Test-Path $tmpHome) { Remove-Item $tmpHome -Recurse -Force -ErrorAction SilentlyContinue }
  }
} else {
  Write-Host "[3/5] 跳过烟雾校验..."
}

$builtSetup = $false
if (-not $NoInstaller) {
  $makensis = Find-MakeNsis
  if ($makensis -and (Test-Path $NsiScript)) {
    $UiBuildDir = Join-Path $BuildDir "installer-ui"
    $VersionNum = if ($Version -match '^([0-9]+\.[0-9]+\.[0-9]+)') { "$($Matches[1]).0" } else { "0.0.0.0" }
    Write-Host "[4/5] 编译安装向导原生 UI 与 NSIS 安装包: $SetupPath"
    Build-InstallerUiAssets $UiBuildDir
    & $makensis /INPUTCHARSET UTF8 /V2 "/DAPP_VERSION=$Version" "/DAPP_VERSION_NUM=$VersionNum" "/DSTAGE_DIR=$StageDir" "/DUI_BUILD_DIR=$UiBuildDir" "/DICON_FILE=$AppIco" "/DOUT_FILE=$SetupPath" $NsiScript
    if ($LASTEXITCODE -ne 0) { throw "makensis 编译安装包失败 (exit=$LASTEXITCODE)" }
    $builtSetup = $true
  } else {
    Write-Host "[4/5] 未检测到 NSIS (makensis.exe)，跳过图形安装包构建（可通过 winget install NSIS.NSIS 安装）。"
  }
} else {
  Write-Host "[4/5] 跳过图形安装包构建..."
}

if (-not $NoZip) {
  Write-Host "[5/5] 压缩便携包: $ZipPath"
  Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -CompressionLevel Optimal -Force
} else {
  Write-Host "[5/5] 跳过便携压缩包..."
}

# 自动推导发行渠道（支持 -Channel 覆盖），产出 GitHub Releases 在线更新清单 release-manifest.json 与顶层 SHA256SUMS.txt
if ([string]::IsNullOrWhiteSpace($Channel)) {
  if ($Version -match '(?i)(^|[-.])nightly([-.]|$)') {
    $Channel = "nightly"
  } elseif ($Version -match '-') {
    $Channel = "develop"
  } else {
    $Channel = "stable"
  }
}
$ReleaseTag = if ($Version.StartsWith("v")) { $Version } else { "v$Version" }
$ManifestPath = Join-Path $DistRoot "release-manifest.json"
$DistSumsPath = Join-Path $DistRoot "SHA256SUMS.txt"
$Targets = [ordered]@{}
$UploadFiles = @()

if ($builtSetup -and (Test-Path $SetupPath)) {
  $fi = Get-Item $SetupPath
  $h = (Get-FileHash -Path $SetupPath -Algorithm SHA256).Hash.ToLowerInvariant()
  $Targets["win-x64-setup"] = [ordered]@{
    file   = $fi.Name
    size   = [int64]$fi.Length
    sha256 = $h
  }
  $UploadFiles += $SetupPath
}
if (-not $NoZip -and (Test-Path $ZipPath)) {
  $fi = Get-Item $ZipPath
  $h = (Get-FileHash -Path $ZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
  $Targets["win-x64-portable"] = [ordered]@{
    file   = $fi.Name
    size   = [int64]$fi.Length
    sha256 = $h
  }
  $UploadFiles += $ZipPath
}

if ($Targets.Count -gt 0) {
  # 若 dist/release-manifest.json 已包含同版本的非 Windows 平台（如 linux-x64），保留合并且不复活本次跳过的 Windows 目标
  if (Test-Path $ManifestPath) {
    try {
      $existing = Get-Content -Path $ManifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
      if ($existing.version -eq $Version -and $existing.targets) {
        foreach ($prop in $existing.targets.PSObject.Properties) {
          if ($prop.Name -notlike "win-x64-*" -and -not $Targets.Contains($prop.Name)) {
            $Targets[$prop.Name] = [ordered]@{
              file   = [string]$prop.Value.file
              size   = [int64]$prop.Value.size
              sha256 = [string]$prop.Value.sha256
            }
          }
        }
      }
    } catch {}
  }

  # 按全部合并目标统一产出 2 空格 LF 格式化 JSON 与顶层 SHA256SUMS.txt（避免覆盖 linux-x64 校验行）
  $publishedAt = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
  $targetJsonBlocks = @()
  $mergedSumLines = @()
  foreach ($k in $Targets.Keys) {
    $t = $Targets[$k]
    $escFile = $t.file.Replace('\', '\\').Replace('"', '\"')
    $targetJsonBlocks += "    `"$k`": {`n      `"file`": `"$escFile`",`n      `"size`": $($t.size),`n      `"sha256`": `"$($t.sha256)`"`n    }"
    $mergedSumLines += "$($t.sha256)  $($t.file)"
  }
  $manifestJson = "{`n  `"version`": `"$Version`",`n  `"channel`": `"$Channel`",`n  `"published_at`": `"$publishedAt`",`n  `"tag`": `"$ReleaseTag`",`n  `"targets`": {`n" + ($targetJsonBlocks -join ",`n") + "`n  }`n}`n"
  Write-Utf8NoBom $ManifestPath $manifestJson
  Write-Utf8NoBom $DistSumsPath (($mergedSumLines -join "`n") + "`n")
  $UploadFiles += $ManifestPath
  $UploadFiles += $DistSumsPath
}

$appSizeMb = [math]::Round((Get-Item (Join-Path $StageDir "dsh_desktop.exe")).Length / 1MB, 2)
$agentSizeKb = [math]::Round((Get-Item (Join-Path $StageDir "dsh_cua_agent.exe")).Length / 1KB, 1)
$cliSizeMb = [math]::Round((Get-Item (Join-Path $StageDir "dsh_cli.exe")).Length / 1MB, 2)
Write-Host ""
Write-Host "打包完成:"
Write-Host "  版本 / 渠道 : $Version ($Channel)"
Write-Host "  主程序     : dsh_desktop.exe ($appSizeMb MB)"
Write-Host "  命令行工具 : dsh_cli.exe ($cliSizeMb MB)"
Write-Host "  隔离代理   : dsh_cua_agent.exe ($agentSizeKb KB)"
if ($builtSetup) {
  $setupSizeMb = [math]::Round((Get-Item $SetupPath).Length / 1MB, 2)
  Write-Host "  安装向导包 : $SetupPath ($setupSizeMb MB)"
}
if (-not $NoZip) {
  $zipSizeMb = [math]::Round((Get-Item $ZipPath).Length / 1MB, 2)
  Write-Host "  便携压缩包 : $ZipPath ($zipSizeMb MB)"
}
if ($Targets.Count -gt 0) {
  Write-Host "  更新清单   : $ManifestPath"
  Write-Host "  顶层校验   : $DistSumsPath"
  $preFlag = if ($Channel -eq "stable") { "" } else { " --prerelease" }
  $quoted = ($UploadFiles | ForEach-Object { "`"$_`"" }) -join " "
  Write-Host ""
  Write-Host "发布到 GitHub Releases 参考命令:"
  Write-Host "  gh release create $ReleaseTag $quoted --title `"DSH-N $Version`"$preFlag --generate-notes"
}
