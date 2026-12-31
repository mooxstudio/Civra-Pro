<#
    Civra Pro 安装程序打包脚本（正常用法是双击同目录的 package_installer.bat）

      package_installer.bat                  完整构建 + 生成安装程序
      package_installer.bat -SkipBuild       用现成产物，不重新构建
      package_installer.bat -NoSign          跳过数字签名（仍嵌入证书）
      package_installer.bat -TestInstall     打完包后静默安装→检查→静默卸载，全链路自检

    产物：一次打包同时生成完整安装包与更新包（不带模型），输出文件夹直接使用版本号 + 后缀：
            <项目>\Release\<版本>-full\     完整安装包（含 0.6B 识别模型与 VAD）
            <项目>\Release\<版本>-update\   更新包（不含模型，覆盖旧版本时保留旧模型）
          每个文件夹内均包含：
            CivraSetup-<版本>-full.exe / CivraSetup-<版本>-update.exe
            payload.dat              安装数据（与 setup 同目录，缺一不可）
            README.txt               安装/卸载说明

    安装后：程序本体在 %LOCALAPPDATA%\Programs\Civra\Civra Pro.exe，
            卸载程序为安装目录里的 CivraUninstall.exe，
            同时登记在 HKCU\...\Uninstall\Civra（设置 → 应用 → 已安装的应用）。
#>
[CmdletBinding()]
param(
    [switch]$SkipBuild,
    [switch]$NoSign,
    [switch]$TestInstall,
    [switch]$NoCudaRuntime,
    [string]$FfmpegDir,
    [string]$OutRoot
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
if (-not $OutRoot) { $OutRoot = Join-Path $Root 'Release' }

# 安装程序/卸载程序现在都要管理员权限（装证书、写 HKU\<SID>），
# 自检必须是提权进程，否则会卡在 UAC 上。这里自动提权重跑整个脚本。
if ($TestInstall) {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $isAdmin  = (New-Object Security.Principal.WindowsPrincipal($identity)).IsInRole(
                    [Security.Principal.WindowsBuiltInRole]::Administrator)
    if (-not $isAdmin) {
        Write-Host '安装/卸载自检需要管理员权限，正在请求提权…' -ForegroundColor Yellow
        $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"' + $PSCommandPath + '"'), '-TestInstall')
        foreach ($s in @('SkipBuild', 'NoSign', 'NoCudaRuntime')) {
            if ((Get-Variable $s -ValueOnly)) { $argList += "-$s" }
        }
        if ($FfmpegDir) { $argList += @('-FfmpegDir', $FfmpegDir) }
        if ($OutRoot)   { $argList += @('-OutRoot',   $OutRoot) }
        $p = Start-Process powershell -ArgumentList $argList -Verb RunAs -Wait -PassThru
        exit $p.ExitCode
    }
}

$AppName   = 'Civra Pro'
$BinDir    = Join-Path $Root 'build\bin\x64\Release'
$ProjFile  = Join-Path $Root 'src\ui\CivraWinUI.vcxproj'
$CertDir   = Join-Path $Root 'certs'
$Installer = Join-Path $Root 'src\installer'
$ResType   = 'CIVRA_CERT'

function Write-Step($t) { Write-Host "`n=== $t ===" -ForegroundColor Cyan }
function Write-Ok($t)   { Write-Host "  [ok] $t" -ForegroundColor Green }
function Write-Warn2($t){ Write-Host "  [!]  $t" -ForegroundColor Yellow }
function Write-Err2($t) { Write-Host "  [x]  $t" -ForegroundColor Red }

# 直接永久删除文件/目录（绕过 PowerShell 提供程序，不进入回收站，也不受别名/配置影响）
function Remove-Direct {
    param(
        [string]$Path,
        [switch]$IgnoreErrors
    )
    if ([string]::IsNullOrWhiteSpace($Path)) { return }
    try {
        if (-not (Test-Path -LiteralPath $Path)) { return }
        $item = Get-Item -LiteralPath $Path -Force
        if ($item.PSIsContainer) {
            Get-ChildItem -LiteralPath $Path -Recurse -Force -ErrorAction SilentlyContinue | ForEach-Object {
                try { $_.Attributes = [IO.FileAttributes]::Normal } catch { }
            }
            $item.Attributes = [IO.FileAttributes]::Normal
            [IO.Directory]::Delete($Path, $true)
        } else {
            $item.Attributes = [IO.FileAttributes]::Normal
            [IO.File]::Delete($Path)
        }
    } catch {
        if (-not $IgnoreErrors) { throw }
    }
}

# 字节级签名封装。注意：调用点可能早于「编译安装程序」这一步（主程序必须在
# 生成 payload.dat 之前签好名），所以函数定义放在脚本前部。
function Invoke-Sign([string]$file, [string]$label) {
    if ($NoSign) { Write-Warn2 "$label 按参数跳过签名"; return }
    $signBat = Join-Path $Root 'scripts\sign.bat'
    if (-not (Test-Path $signBat)) { Write-Warn2 'sign.bat 不存在，跳过签名'; return }
    $env:FORCE = '1'
    & cmd /c "`"$signBat`" `"$file`"" 2>&1 | ForEach-Object { Write-Host "  $_" }
    $env:FORCE = $null
    $st = (Get-AuthenticodeSignature $file).Status
    if ($st -eq 'NotSigned') { Write-Warn2 "$label 签名未生效（产物为未签名版本）" }
    else { Write-Ok "$label 签名状态: $st" }
}

$msbuild = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe',
    'C:\Program Files\Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\MSBuild.exe'
) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $msbuild) { throw 'MSBuild.exe 未找到（需要 VS2022 或 Build Tools）' }

# ---- 版本号：唯一来源是 version.h -----------------------------------------
$version = '0.0.0'
$verParts = @(1, 0, 0)
$verH = Join-Path $Root 'src\core\version.h'
if (Test-Path $verH) {
    $txt = [IO.File]::ReadAllText($verH)
    $nums = @()
    foreach ($k in @('MAJOR', 'MINOR', 'PATCH')) {
        if ($txt -match "#define\s+APP_VERSION_$k\s+(\d+)") { $nums += [int]$Matches[1] }
    }
    if ($nums.Count -eq 3) { $version = $nums -join '.'; $verParts = $nums }
}

$StageDir = Join-Path $OutRoot "_stage-$version"          # 待安装文件（payload 的内容）
$PkgName  = "$version-full"
$PkgDir   = Join-Path $OutRoot $PkgName
$UpdatePkgName = "$version-update"
$UpdatePkgDir  = Join-Path $OutRoot $UpdatePkgName
$FullSetupName   = "CivraSetup-$version-full.exe"
$UpdateSetupName = "CivraSetup-$version-update.exe"

Write-Host "Civra Pro 安装程序打包 / 版本 $version"
Write-Host "  完整包输出 : $PkgDir"
Write-Host "  更新包输出 : $UpdatePkgDir"

# ================================================================ 1. 构建主程序
if (-not $SkipBuild) {
    Write-Step '1/9 构建 Release|x64'
    Get-Process -Name $AppName -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 500
    & $msbuild $ProjFile /restore /m /nologo /v:minimal /p:Configuration=Release /p:Platform=x64
    if ($LASTEXITCODE -ne 0) { throw "构建失败（exit $LASTEXITCODE）" }
    Write-Ok '构建完成'
} else {
    Write-Step '1/9 跳过构建'
}

$srcExe = Join-Path $BinDir "$AppName.exe"
if (-not (Test-Path $srcExe)) { throw "找不到 $srcExe，请先构建" }

# ================================================================ 2. 暂存目录
Write-Step '2/9 准备暂存目录（将被装进安装包的文件树）'
Remove-Direct $StageDir
New-Item -ItemType Directory -Path $StageDir -Force | Out-Null

# ================================================================ 3. 应用本体
Write-Step '3/9 复制应用本体（含 Windows App SDK 自包含运行时）'
& robocopy $BinDir $StageDir /E /XF *.pdb /NFL /NDL /NJH /NJS /NP /R:1 /W:1 | Out-Null
if ($LASTEXITCODE -ge 8) { throw "robocopy 失败（exit $LASTEXITCODE）" }
Write-Ok ("应用文件 " + (Get-ChildItem $StageDir -Recurse -File).Count + " 个")

# 框架语言卫星 *.mui 必须与 exe 同级（PE 加载器按 <语言>\<dll>.mui 查找），无法打包；
# 应用只支持中/英，其余语言目录删掉即回退英文，不影响运行。
$keepLangs = @('en-us', 'zh-CN', 'zh-TW')
$dropped = @(Get-ChildItem $StageDir -Directory | Where-Object {
    $keepLangs -notcontains $_.Name -and
    (Get-ChildItem $_.FullName -Filter '*.mui' -File -ErrorAction SilentlyContinue)
})
if ($dropped.Count -gt 0) {
    $dropped | ForEach-Object { Remove-Direct $_.FullName }
    Write-Ok ("语言卫星目录只保留 $($keepLangs -join '/')，移除 $($dropped.Count) 个其余语言（回退英文）")
}

# ================================================================ 4. 运行库
Write-Step '4/9 补齐运行库（VC++ CRT / Vulkan loader / CUDA cuBLAS）'
$crtBases = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Redist\MSVC'
) | Where-Object { Test-Path $_ }

$crtCopied = 0
foreach ($base in $crtBases) {
    $ver = Get-ChildItem $base -Directory | Where-Object { $_.Name -match '^\d+\.' } |
        Sort-Object { [version]($_.Name) } -Descending | Select-Object -First 1
    if (-not $ver) { continue }
    foreach ($sub in @('Microsoft.VC143.CRT', 'Microsoft.VC143.OpenMP')) {
        $d = Join-Path $ver.FullName "x64\$sub"
        if (-not (Test-Path $d)) { continue }
        Get-ChildItem $d -Filter '*.dll' | ForEach-Object {
            Copy-Item $_.FullName (Join-Path $StageDir $_.Name) -Force
            $script:crtCopied++
        }
    }
    if ($crtCopied -gt 0) { break }
}
if ($crtCopied -eq 0) { throw '未找到 VC++ 可再发行 CRT（需要 VS2022 的 VC\Redist\MSVC）' }
Write-Ok "VC++ 运行库 $crtCopied 个（应用本地部署，目标机无需装 VC_redist）"

$vulkanSrc = $null
if ($env:VULKAN_SDK -and (Test-Path (Join-Path $env:VULKAN_SDK 'Bin\vulkan-1.dll'))) {
    $vulkanSrc = Join-Path $env:VULKAN_SDK 'Bin\vulkan-1.dll'
} elseif (Test-Path 'C:\Windows\System32\vulkan-1.dll') {
    $vulkanSrc = 'C:\Windows\System32\vulkan-1.dll'
}
if ($vulkanSrc) {
    Copy-Item $vulkanSrc (Join-Path $StageDir 'vulkan-1.dll') -Force
    Write-Ok ("vulkan-1.dll ← $vulkanSrc  (" + (Get-Item $vulkanSrc).VersionInfo.FileVersion + ")")
} else {
    Write-Warn2 'vulkan-1.dll 未找到，GPU 加速不可用'
}

$cudaDlls = @('cublas64_13.dll', 'cublasLt64_13.dll')
if ($NoCudaRuntime) {
    Write-Warn2 '按参数跳过 CUDA 运行时（-NoCudaRuntime）：CUDA 后端不可用，将回退 Vulkan'
} else {
    $cudaDirs = @()
    foreach ($base in @($env:CUDA_PATH, 'C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.5')) {
        if ($base) { $cudaDirs += (Join-Path $base 'bin\x64'); $cudaDirs += (Join-Path $base 'bin') }
    }
    $toolkitRoot = 'C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA'
    if (Test-Path $toolkitRoot) {
        Get-ChildItem $toolkitRoot -Directory | Where-Object { $_.Name -like 'v13*' } |
            Sort-Object Name -Descending | ForEach-Object {
                $cudaDirs += (Join-Path $_.FullName 'bin\x64')
                $cudaDirs += (Join-Path $_.FullName 'bin')
            }
    }
    $cudaSrc = $null
    foreach ($d in $cudaDirs) {
        if ((Test-Path (Join-Path $d $cudaDlls[0])) -and (Test-Path (Join-Path $d $cudaDlls[1]))) { $cudaSrc = $d; break }
    }
    if ($cudaSrc) {
        $cudaDst = Join-Path $StageDir 'resources\cuda'
        New-Item -ItemType Directory -Path $cudaDst -Force | Out-Null
        $cudaMB = 0
        foreach ($n in $cudaDlls) {
            $src = Join-Path $cudaSrc $n
            Copy-Item $src (Join-Path $cudaDst $n) -Force
            $cudaMB += (Get-Item $src).Length / 1MB
        }
        $ver = (Get-Item (Join-Path $cudaSrc $cudaDlls[0])).VersionInfo.FileVersion
        Write-Ok ("CUDA cuBLAS ← $cudaSrc  → resources\cuda  ($([int]$cudaMB) MB, $ver)")
    } else {
        Write-Warn2 '未找到 cublas64_13.dll / cublasLt64_13.dll：CUDA 后端不可用（自动回退 Vulkan）'
    }
}

# ================================================================ 5. ffmpeg
Write-Step '5/9 收集 ffmpeg（音频文件转写用）'
$ffCandidates = @()
if ($FfmpegDir) { $ffCandidates += $FfmpegDir }
$ffCandidates += @('D:\ffmpeg-master-latest-win64-gpl-shared\bin', 'C:\MediaToolkit', 'C:\ffmpeg\bin')
$ffDir = $null
foreach ($c in $ffCandidates) {
    if ($c -and (Test-Path (Join-Path $c 'ffmpeg.exe'))) { $ffDir = $c; break }
}
if (-not $ffDir) { Write-Warn2 '未找到 ffmpeg.exe，音频文件转写不可用（实时识别不受影响）' }
else {
    $dst = Join-Path $StageDir 'resources\ffmpeg'
    New-Item -ItemType Directory -Path $dst -Force | Out-Null
    Copy-Item (Join-Path $ffDir 'ffmpeg.exe') $dst -Force
    Get-ChildItem $ffDir -Filter '*.dll' -ErrorAction SilentlyContinue |
        ForEach-Object { Copy-Item $_.FullName $dst -Force }
    $ffMB = [int]((Get-ChildItem $dst -File | Measure-Object Length -Sum).Sum / 1MB)
    Write-Ok "ffmpeg ← $ffDir  ($ffMB MB)"
}

# ================================================================ 6. 数据
Write-Step '6/9 收集运行数据（模型 / VAD / 语言包 / 图标 / 证书）'
$modelsSrc = Join-Path $Root 'resources\models'
if (Test-Path $modelsSrc) {
    $modelsDst = Join-Path $StageDir 'resources\models'
    New-Item -ItemType Directory -Path $modelsDst -Force | Out-Null
    foreach ($g in (Get-ChildItem $modelsSrc -Recurse -File -Filter '*.gguf')) {
        if ($g.Name -match '1\.7B') {
            Write-Warn2 ("跳过 " + $g.Name + "（1.7B 模型不随包分发）")
            continue
        }
        $rel = $g.FullName.Substring($modelsSrc.Length).TrimStart('\')
        $out = Join-Path $modelsDst $rel
        New-Item -ItemType Directory -Path (Split-Path $out -Parent) -Force | Out-Null
        Copy-Item $g.FullName $out -Force
        Write-Ok ("resources\models\" + $rel + "  (" + [int]($g.Length / 1MB) + " MB)")
    }
    $vadSrc = Join-Path $modelsSrc 'vad'
    if (Test-Path $vadSrc) {
        $vadDst = Join-Path $modelsDst 'vad'
        New-Item -ItemType Directory -Path $vadDst -Force | Out-Null
        Get-ChildItem $vadSrc -File | ForEach-Object { Copy-Item $_.FullName $vadDst -Force }
        Write-Ok ("resources\models\vad\  " + (Get-ChildItem $vadDst -File).Count + " 个文件")
    }
} else {
    Write-Warn2 'models 目录不存在，包内无模型'
}

$langSrc = Join-Path $Root 'locales'
if (Test-Path $langSrc) {
    $langDst = Join-Path $StageDir 'locales'
    New-Item -ItemType Directory -Path $langDst -Force | Out-Null
    Get-ChildItem $langSrc -File | ForEach-Object { Copy-Item $_.FullName $langDst -Force }
    Write-Ok ("locales\  " + (Get-ChildItem $langDst -File).Count + " 个文件")
}

$uiSrc = Join-Path $Root 'resources\UI'
if (Test-Path $uiSrc) {
    $uiDst = Join-Path $StageDir 'resources\UI'
    New-Item -ItemType Directory -Path $uiDst -Force | Out-Null
    Get-ChildItem $uiSrc -File | ForEach-Object { Copy-Item $_.FullName $uiDst -Force }
    Write-Ok ("resources\UI\  " + (Get-ChildItem $uiDst -File).Count + " 个文件")
}

# 只分发公钥证书：.pfx 里有私钥，进了安装包就等于把签名密钥发给所有人，
# 谁拿到都能签一个冒充 Civra 的程序。
$certFiles = @()
if (Test-Path $CertDir) {
    $certFiles = @(Get-ChildItem $CertDir -File -Recurse | Where-Object {
        $_.Name -notmatch '^说明\.' -and $_.Extension -ne '.pfx'
    })
    $skippedPfx = @(Get-ChildItem $CertDir -File -Recurse -Filter '*.pfx')
    if ($skippedPfx.Count -gt 0) { Write-Ok "证书私钥（*.pfx）不打包：$($skippedPfx.Count) 个已跳过" }
    if ($certFiles.Count -gt 0) {
        $certDst = Join-Path $StageDir 'resources\证书'
        New-Item -ItemType Directory -Path $certDst -Force | Out-Null
        foreach ($c in $certFiles) { Copy-Item $c.FullName (Join-Path $certDst $c.Name) -Force }
        Write-Ok ("resources\证书\  " + $certFiles.Count + " 个文件")
    }
}

# 设置统一走 HKCU\Software\civra\recognize_gui，卸载时由卸载程序一并清理。
# 结果目录 Result\ 仍在程序目录下自动创建（用户目录，可写）。

# ================================================================ 7. 证书资源
Write-Step '7/9 嵌入证书资源到 Civra Pro.exe'
if (-not ('CivraPkg.Res' -as [type])) {
    Add-Type -Namespace CivraPkg -Name Res -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
public static extern IntPtr BeginUpdateResourceW(string file, bool del);
[DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
public static extern bool UpdateResourceW(IntPtr h, string type, string name, ushort lang, IntPtr data, int size);
[DllImport("kernel32.dll", SetLastError=true)]
public static extern bool EndUpdateResourceW(IntPtr h, bool discard);
[DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
public static extern IntPtr LoadLibraryExW(string file, IntPtr h, uint flags);
[DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
public static extern IntPtr FindResourceW(IntPtr h, string name, string type);
[DllImport("kernel32.dll", SetLastError=true)]
public static extern IntPtr LoadResource(IntPtr h, IntPtr res);
[DllImport("kernel32.dll", SetLastError=true)]
public static extern uint SizeofResource(IntPtr h, IntPtr res);
[DllImport("kernel32.dll", SetLastError=true)]
public static extern IntPtr LockResource(IntPtr res);
[DllImport("kernel32.dll", SetLastError=true)]
public static extern bool FreeLibrary(IntPtr h);

public static bool Update(IntPtr h, string type, string name, byte[] data)
{
    IntPtr p = Marshal.AllocHGlobal(Math.Max(1, data.Length));
    try { Marshal.Copy(data, 0, p, data.Length); return UpdateResourceW(h, type, name, 0, p, data.Length); }
    finally { Marshal.FreeHGlobal(p); }
}

public static byte[] Read(string exe, string type, string name)
{
    IntPtr m = LoadLibraryExW(exe, IntPtr.Zero, 0x2);
    if (m == IntPtr.Zero) return null;
    try
    {
        IntPtr r = FindResourceW(m, name, type);
        if (r == IntPtr.Zero) return null;
        uint size = SizeofResource(m, r);
        IntPtr loaded = LoadResource(m, r);
        if (loaded == IntPtr.Zero) return null;
        IntPtr p = LockResource(loaded);
        if (p == IntPtr.Zero) return null;
        byte[] buf = new byte[size];
        Marshal.Copy(p, buf, 0, (int)size);
        return buf;
    }
    finally { FreeLibrary(m); }
}
'@
}

$stageExe = Join-Path $StageDir "$AppName.exe"
if ($certFiles.Count -gt 0) {
    $h = [CivraPkg.Res]::BeginUpdateResourceW($stageExe, $false)
    if ($h -eq [IntPtr]::Zero) { throw 'BeginUpdateResource 失败（exe 被占用？）' }
    $done = $false
    try {
        foreach ($f in $certFiles) {
            $bytes = [IO.File]::ReadAllBytes($f.FullName)
            $rname = $f.Name.ToUpperInvariant()
            if (-not [CivraPkg.Res]::Update($h, $ResType, $rname, $bytes)) { throw "UpdateResource 失败: $rname" }
            Write-Ok ("嵌入 $rname  ($($bytes.Length) 字节)")
        }
        [void][CivraPkg.Res]::EndUpdateResourceW($h, $false)
        $done = $true
    } finally {
        if (-not $done) { [void][CivraPkg.Res]::EndUpdateResourceW($h, $true) }
    }

    # 回读校验：从 exe 里取出来和源文件比 SHA256
    $sha = [Security.Cryptography.SHA256]::Create()
    $bad = @()
    foreach ($f in $certFiles) {
        $rname = $f.Name.ToUpperInvariant()
        $back = [CivraPkg.Res]::Read($stageExe, $ResType, $rname)
        if (-not $back) { $bad += "$rname 读不到"; continue }
        $h1 = (Get-FileHash $f.FullName -Algorithm SHA256).Hash
        $h2 = [BitConverter]::ToString($sha.ComputeHash($back)).Replace('-', '')
        if ($h1 -ne $h2) { $bad += "$rname 内容不一致" }
    }
    if ($bad.Count -gt 0) { throw ('证书资源校验失败: ' + ($bad -join '; ')) }
    Write-Ok "回读校验通过（$($certFiles.Count) 个资源字节一致）"
} else {
    Write-Warn2 '证书文件夹为空，跳过嵌入'
}

# ================================================================ 依赖闭合检查
Write-Step '依赖闭合检查（缺一个 DLL 目标机就启动不了）'
$dumpbin = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC'
) | Where-Object { Test-Path $_ } |
    ForEach-Object { Get-ChildItem $_ -Directory | Sort-Object Name -Descending | Select-Object -First 1 } |
    ForEach-Object { Join-Path $_.FullName 'bin\Hostx64\x64\dumpbin.exe' } |
    Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $dumpbin) { Write-Warn2 'dumpbin 未找到，跳过依赖检查' }
else {
    $present = @{}
    Get-ChildItem $StageDir -File -Filter '*.dll' | ForEach-Object { $present[$_.Name.ToUpperInvariant()] = $true }
    $cudaBin = Join-Path $StageDir 'resources\cuda'
    if (Test-Path $cudaBin) {
        Get-ChildItem $cudaBin -File -Filter '*.dll' | ForEach-Object { $present[$_.Name.ToUpperInvariant()] = $true }
    }

    $sysCache = @{}
    function Test-SystemDll([string]$name, [hashtable]$cache) {
        if ($name -match '^(api|ext)-ms-win-') { return $true }
        if ($cache.ContainsKey($name)) { return $cache[$name] }
        $ok = Test-Path (Join-Path $env:WINDIR "System32\$name")
        $cache[$name] = $ok
        return $ok
    }

    $missing = @()
    $delayOnly = @()
    foreach ($bin in @($stageExe) + (Get-ChildItem $StageDir -File -Filter '*.dll' | ForEach-Object FullName)) {
        $binName = [IO.Path]::GetFileName($bin)
        $out = & $dumpbin /nologo /dependents $bin 2>$null
        $mode = 'hard'
        foreach ($line in $out) {
            if ($line -match 'delay load') { $mode = 'delay'; continue }
            if ($line -match '^\s+([\w\-\.]+\.dll)\s*$') {
                $dll = $Matches[1]
                if ($present.ContainsKey($dll.ToUpperInvariant())) { continue }
                if (Test-SystemDll $dll $sysCache) { continue }
                if ($mode -eq 'delay') { $delayOnly += "$binName → $dll" }
                else { $missing += "$binName → $dll" }
            }
        }
    }

    if ($missing.Count -eq 0) { Write-Ok '硬依赖全部满足' }
    else {
        Write-Err2 '以下硬依赖缺失，目标机可能无法启动：'
        $missing | Sort-Object -Unique | ForEach-Object { Write-Err2 "  $_" }
    }
    if ($delayOnly.Count -gt 0) {
        Write-Warn2 '延迟加载依赖（缺失仅为功能降级）：'
        $delayOnly | Sort-Object -Unique | ForEach-Object { Write-Warn2 "  $_" }
    }
}

# 主程序里刚嵌过证书资源（等于改写了 PE），必须在这里就签名：
# payload.dat 是下一步按字节打包的，签完名再打包，装到用户机器上的 exe 才是已签名的。
Invoke-Sign $stageExe 'Civra Pro.exe'

# ================================================================ 8. payload.dat（完整包 + 更新包）
Write-Step '8/9 生成安装数据 payload.dat（完整包 + 更新包）'
$fullPayloadPath   = Join-Path $OutRoot "_payload-full-$version.dat"
$updatePayloadPath = Join-Path $OutRoot "_payload-update-$version.dat"

function Write-PayloadFile([string]$path, [string]$magicText, [bool]$skipGguf) {
    Remove-Direct $path
    $magic = [Text.Encoding]::ASCII.GetBytes($magicText)
    if ($magic.Length -ne 16) { throw "payload magic 必须为 16 字节: $magicText" }
    $files = @(Get-ChildItem $StageDir -Recurse -File | Where-Object {
        if ($skipGguf) { return ($_.Extension -ine '.gguf') }
        return $true
    })
    $fs = [IO.File]::Create($path)
    try {
        $fs.Write($magic, 0, 16)
        foreach ($f in $files) {
            $rel = $f.FullName.Substring($StageDir.Length + 1)
            $nameBytes = [Text.Encoding]::UTF8.GetBytes($rel)
            if ($nameBytes.Length -gt 4096) { throw "路径过长：$rel" }
            $fs.Write([BitConverter]::GetBytes([uint16]$nameBytes.Length), 0, 2)
            $fs.Write($nameBytes, 0, $nameBytes.Length)
            $fs.Write([BitConverter]::GetBytes([uint64]$f.Length), 0, 8)
            $in = [IO.File]::OpenRead($f.FullName)
            try { $in.CopyTo($fs) } finally { $in.Dispose() }
        }
    } finally {
        $fs.Dispose()
    }
    $mb = [math]::Round((Get-Item $path).Length / 1MB, 1)
    return @{ Count = $files.Count; MB = $mb }
}

$fullRes   = Write-PayloadFile $fullPayloadPath   'CIVRAPAYLOAD0001' $false
$updateRes = Write-PayloadFile $updatePayloadPath 'CIVRAPAYLOADU001' $true
Write-Ok "完整包 payload.dat  $($fullRes.Count) 个文件，$($fullRes.MB) MB"
Write-Ok "更新包 payload.dat  $($updateRes.Count) 个文件，$($updateRes.MB) MB（不含 .gguf 模型）"

# ================================================================ 9. 安装程序 / 卸载程序
Write-Step '9/9 编译安装程序与独立卸载程序'

# 先编译卸载程序（安装程序要把它当资源嵌进去），签名后再编译安装程序，
# 这样最终嵌进 payload 的卸载程序也是已签名的。
$uninstProj = Join-Path $Installer 'CivraUninstaller.vcxproj'
$setupProj  = Join-Path $Installer 'CivraSetup.vcxproj'
$verArgs = @("/p:RcVerMajor=$($verParts[0])", "/p:RcVerMinor=$($verParts[1])", "/p:RcVerPatch=$($verParts[2])")

# 安装程序把代码签名证书以 RCDATA 内嵌（IDR_CERT），rc 里引用 src\installer\certs\civra.cer，
# 所以必须在编译之前从 certs\certificate.pem 转出 DER。
$cerSrc = Join-Path $CertDir 'certificate.pem'
$cerOut = Join-Path $Installer 'certs\civra.cer'
if (Test-Path $cerSrc) {
    New-Item -ItemType Directory -Path (Split-Path $cerOut) -Force | Out-Null
    try {
        $x509 = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cerSrc)
        [IO.File]::WriteAllBytes($cerOut, $x509.RawData)
        Write-Ok "src\installer\certs\civra.cer  $($x509.RawData.Length) 字节  $($x509.Subject)"
    } catch {
        throw "证书转换失败（certs\certificate.pem → src\installer\certs\civra.cer）：$($_.Exception.Message)"
    }
} elseif (Test-Path $cerOut) {
    Write-Warn2 '没有 certificate.pem，沿用现有的 src\installer\certs\civra.cer'
} else {
    throw '缺少证书：certs\certificate.pem 不存在，src\installer\certs\civra.cer 也没有'
}

& $msbuild $uninstProj /nologo /v:minimal /p:Configuration=Release /p:Platform=x64 @verArgs
if ($LASTEXITCODE -ne 0) { throw "卸载程序编译失败（exit $LASTEXITCODE）" }
$uninstExe = Join-Path $Root 'build\installer\Release\CivraUninstall.exe'
if (-not (Test-Path $uninstExe)) { throw "找不到 $uninstExe" }
Write-Ok ("CivraUninstall.exe  " + [int]((Get-Item $uninstExe).Length / 1KB) + " KB")

Invoke-Sign $uninstExe 'CivraUninstall.exe'

& $msbuild $setupProj /nologo /v:minimal /p:Configuration=Release /p:Platform=x64 @verArgs
if ($LASTEXITCODE -ne 0) { throw "安装程序编译失败（exit $LASTEXITCODE）" }
$setupExe = Join-Path $Root 'build\installer\Release\CivraSetup.exe'
if (-not (Test-Path $setupExe)) { throw "找不到 $setupExe" }
Write-Ok ("CivraSetup.exe  " + [int]((Get-Item $setupExe).Length / 1KB) + " KB")

# 主程序已在 payload 打包前签名（见上面第 7/9 步），这里只处理安装程序本身
Invoke-Sign $setupExe 'CivraSetup.exe'

# ================================================================ 输出目录
Write-Step '整理输出目录'
foreach ($d in @($PkgDir, $UpdatePkgDir)) {
    Remove-Direct $d
    New-Item -ItemType Directory -Path $d -Force | Out-Null
}
Copy-Item $setupExe (Join-Path $PkgDir $FullSetupName) -Force
Copy-Item $fullPayloadPath (Join-Path $PkgDir 'payload.dat') -Force
Copy-Item $setupExe (Join-Path $UpdatePkgDir $UpdateSetupName) -Force
Copy-Item $updatePayloadPath (Join-Path $UpdatePkgDir 'payload.dat') -Force
Write-Ok "$FullSetupName"
Write-Ok "$UpdateSetupName"
Write-Ok 'payload.dat（完整包 + 更新包）'

$readme = @'
======================================================================
 Civra Pro 安装包  v__VERSION__
 构建时间：__DATE__
======================================================================
__KINDNOTE__
【安装】
  1. 把 __SETUPFILE__ 和 payload.dat 放在同一个文件夹里
     （两者缺一不可，payload.dat 就是全部的安装数据）。
  2. 双击 __SETUPFILE__，确认安装位置后点击操作按钮（未安装显示“安装”，
     已安装旧版本显示“更新”，已安装当前或更新版本显示“重新安装”，完整包与更新包一致）。
  3. 装完这一页点“完成”即可退出；勾着“完成后打开 Civra Pro”就会顺手打开程序。
     装完那一页所有选项都已落盘并锁定，取消按钮也会变灰，只剩“完成”一个出口。
     开始菜单会生成 “Civra” 分组（Civra Pro + 卸载 Civra Pro）。

   安装程序同一时间只允许开一个：重复双击不会装两遍，而是把已打开的窗口切到前台
   （两个实例同时解包会互相覆盖文件）。


  安装程序需要管理员权限（会弹 UAC）：安装时会把 Civra 的代码签名证书写进本机
  「受信任的根证书颁发机构」和「受信任的发布者」，之后打开程序不再显示
  「未知发布者」。程序本体仍装到当前用户目录，用户可写，功能不受影响。

  默认安装位置：%LOCALAPPDATA%\Programs\Civra

【开机自启动】安装程序不再提供这个选项，也不替用户开启。
  开启后随电脑开机自动启动，启动时静默驻留系统托盘，不弹出主界面
  （手动从开始菜单或桌面快捷方式启动仍会正常打开主界面）。
  装完第一次关窗口时程序会问一次（“随电脑开机启动 Civra Pro”开关），
  之后三处都能改，操作的是同一条启动项，改哪边都算数：
    - 程序里：设置 → 开机自启动
    - 系统里：设置 → 应用 → 启动 → Civra Pro
    - 任务管理器 → 启动应用 → Civra Pro

  静默安装（给批量部署用）：
      __SETUPFILE__ /S
      __SETUPFILE__ /S /D=D:\Apps\Civra

【卸载】
  卸载同样需要管理员权限（会弹 UAC），三种方式效果完全一样：
    - 设置 → 应用 → 已安装的应用 → Civra Pro → 卸载
    - 开始菜单 → Civra → 卸载 Civra Pro
    - 直接运行安装目录里的 CivraUninstall.exe
  静默卸载：CivraUninstall.exe /S

  卸载会删除程序目录（含 Result\ 里的识别结果）、HKCU\Software\civra 下的
  程序设置，以及 HKCU\...\Run 里的开机自启动条目（只删 Civra 自己那一条）。

【运行要求】
  Windows 10 2004 (19041) 及以上 / Windows 11，64 位。
  无需另装任何运行库：VC++ 运行库、Windows App SDK 运行时、Vulkan loader
  都已随包提供（应用本地部署），也不需要 .NET / Python。

【GPU 加速】
  设置页可切换：自动 / CUDA / Vulkan / 不使用显卡。
  - NVIDIA 显卡：已附带 CUDA 13 的 cuBLAS（resources\cuda），
    只要装了显卡驱动，无需安装 CUDA Toolkit 就能用 CUDA 后端。
    内置 CUDA 支持 Turing 及更新架构（RTX 20/30/40/50 系、RTX PRO、
    A100/H100/H200/B200 等）；更早的 Maxwell/Pascal/Volta 显卡请用 Vulkan。
  - AMD / Intel 显卡：使用 Vulkan 加速。
  - CUDA 用不上时会自动回退 Vulkan，不影响使用。

【关于证书】
  随包证书为自签名证书，签名只证明文件未被改动，不带来 SmartScreen 信誉。
  要让本机显示“已验证的发布者”，以管理员身份运行
  resources\证书\trust-cert.bat 把根证书装入“受信任的根证书颁发机构”。
'@
$readme = $readme.Replace('__VERSION__', $version).Replace('__DATE__', (Get-Date -Format 'yyyy-MM-dd HH:mm'))
$fullNote = "`r`n【完整安装包】本包含 0.6B 识别模型与 VAD，可直接全新安装，也可覆盖旧版本（会先清理旧目录）。`r`n"
$updateNote = "`r`n【更新包（不含模型）】本包不含识别模型，只能用于更新已安装的旧版本：`r`n  - 会自动定位原安装目录并保留 resources\models 里的现有模型文件；`r`n  - 若目标目录没有旧版本或缺少模型文件，请改用完整安装包（__VERSION__-full）。`r`n"
$fullReadme = $readme.Replace('__SETUPFILE__', $FullSetupName).Replace('__KINDNOTE__', $fullNote)
$updateReadme = $readme.Replace('__SETUPFILE__', $UpdateSetupName).Replace('__KINDNOTE__', ($updateNote.Replace('__VERSION__', $version)))
[IO.File]::WriteAllText((Join-Path $PkgDir 'README.txt'), $fullReadme, (New-Object Text.UTF8Encoding $true))
[IO.File]::WriteAllText((Join-Path $UpdatePkgDir 'README.txt'), $updateReadme, (New-Object Text.UTF8Encoding $true))
Write-Ok 'README.txt（完整包 + 更新包）'

# 暂存目录只是中间产物，装进 payload.dat 之后就没用了
Remove-Direct $StageDir -IgnoreErrors
Remove-Direct $fullPayloadPath -IgnoreErrors
Remove-Direct $updatePayloadPath -IgnoreErrors

# ================================================================ 安装/卸载自检
if ($TestInstall) {
    Write-Step '全链路自检：静默安装 → 检查 → 静默卸载 → 检查'
    $testDir = Join-Path $env:TEMP 'CivraInstallTest'
    Remove-Direct $testDir

    $setup = Join-Path $PkgDir $FullSetupName
    # 自检装到临时目录，但安装程序的逻辑是「换了安装目录就清理旧目录」——
    # 若本机真装过 Civra，这一步会把人家的安装目录删掉。先把卸载项里的
    # InstallLocation 指到自检目录，安装程序就认为「还是同一个位置」，不会去清理。
    $key = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Civra'
    $runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
    $runBefore = $null
    if (Test-Path $runKey) { $runBefore = (Get-ItemProperty $runKey -Name 'Civra Pro' -ErrorAction SilentlyContinue).'Civra Pro' }
    New-Item -Path $key -Force | Out-Null
    New-ItemProperty -Path $key -Name 'InstallLocation' -PropertyType String -Value $testDir -Force | Out-Null
    Remove-Direct $testDir -IgnoreErrors

    # 安装程序要求管理员权限：用 Start-Process 启动（`&` 走 CreateProcess 会因提权要求失败）
    Start-Process -FilePath $setup -ArgumentList @('/S', "/D=$testDir") -Wait
    Start-Sleep -Seconds 2

    $appExe = Join-Path $testDir 'Civra Pro.exe'
    $unExe  = Join-Path $testDir 'CivraUninstall.exe'
    if ((Test-Path $appExe) -and (Test-Path $unExe)) { Write-Ok '安装后文件到位（Civra Pro.exe + CivraUninstall.exe）' }
    else { Write-Err2 '安装后文件缺失' }

    $key = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Civra'
    if (Test-Path $key) {
        $props = Get-ItemProperty $key
        Write-Ok ("已登记到「已安装的应用」：$($props.DisplayName) / $($props.DisplayVersion)")
        Write-Ok ("  卸载命令：$($props.UninstallString)")
        Write-Ok ("  占用大小：$([int]($props.EstimatedSize/1024)) MB")
    } else {
        Write-Err2 '注册表里没有卸载项'
    }
    $lnk = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Civra\Civra Pro.lnk'
    if (Test-Path $lnk) { Write-Ok '开始菜单快捷方式已创建' } else { Write-Warn2 '开始菜单快捷方式缺失' }

    # 开机自启动不归安装程序管：本来没开着的，装完也必须仍然没有（不替用户做选择）
    $runCmd = $null
    if (Test-Path $runKey) { $runCmd = (Get-ItemProperty -Path $runKey -Name 'Civra Pro' -ErrorAction SilentlyContinue).'Civra Pro' }
    if (-not $runBefore) {
        if ($runCmd) { Write-Err2 "安装程序不该写开机自启动，却写了：$runCmd" }
        else { Write-Ok '安装程序没有替用户开启开机自启动（留给程序首次关窗口时询问）' }
    } else {
        if ($runCmd -and $runCmd -like "*$testDir*") { Write-Ok "原有的开机自启动路径已跟随安装目录：$runCmd" }
        elseif ($runCmd) { Write-Err2 "开机自启动指向了别的路径：$runCmd" }
        else { Write-Err2 '原有的开机自启动被安装程序删掉了' }
    }

    if (Test-Path $unExe) {
        Start-Process -FilePath $unExe -ArgumentList '/S' -Wait
        for ($i = 0; $i -lt 40; $i++) {
            Start-Sleep -Milliseconds 500
            if (-not (Test-Path $testDir)) { break }
        }
    }
    Start-Sleep -Milliseconds 500
    if (Test-Path $testDir) { Write-Err2 "卸载后目录仍存在：$testDir" }
    else { Write-Ok '卸载后安装目录已删除' }
    if (Test-Path $key) { Write-Err2 '卸载后注册表卸载项仍存在' } else { Write-Ok '卸载后注册表项已清理' }
    if (Test-Path $lnk) { Write-Warn2 '卸载后开始菜单快捷方式仍在' } else { Write-Ok '卸载后开始菜单快捷方式已删除' }
    $runLeft = $null
    if (Test-Path $runKey) { $runLeft = (Get-ItemProperty -Path $runKey -Name 'Civra Pro' -ErrorAction SilentlyContinue).'Civra Pro' }
    if ($runLeft) { Write-Err2 "卸载后开机自启动仍在：$runLeft" } else { Write-Ok '卸载后开机自启动已清理' }
}

# ================================================================ 汇总
$files = Get-ChildItem $PkgDir -Recurse -File
$totalMB = [math]::Round(($files | Measure-Object Length -Sum).Sum / 1MB, 1)
$ufiles = Get-ChildItem $UpdatePkgDir -Recurse -File
$utotalMB = [math]::Round(($ufiles | Measure-Object Length -Sum).Sum / 1MB, 1)

Write-Host ''
Write-Host '======================================================================' -ForegroundColor Green
Write-Host (" 完整安装包已生成：$PkgDir") -ForegroundColor Green
Write-Host ("   文件 $($files.Count) 个，合计 $totalMB MB（$FullSetupName + payload.dat + README.txt）") -ForegroundColor Green
Write-Host (" 更新包已生成：$UpdatePkgDir") -ForegroundColor Green
Write-Host ("   文件 $($ufiles.Count) 个，合计 $utotalMB MB（$UpdateSetupName + payload.dat + README.txt，不含模型）") -ForegroundColor Green
Write-Host ' 分发时每个文件夹内的 exe 与 payload.dat 必须放在一起' -ForegroundColor Green
Write-Host '======================================================================' -ForegroundColor Green
