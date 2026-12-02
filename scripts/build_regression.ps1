[CmdletBinding()]
param([switch]$CoreOnly)

$ErrorActionPreference = 'Stop'

$projectRoot = Split-Path -Parent $PSScriptRoot
$downloadRoot = Split-Path -Parent $projectRoot

$subst = Join-Path $env:SystemRoot 'System32\subst.exe'
$drive = 'T:'
$driveRoot = "$drive\"
$mountedByScript = $false
$transcriptStarted = $false
$buildRoot = Join-Path $projectRoot 'build'
New-Item -ItemType Directory -Path $buildRoot -Force | Out-Null
$logPath = Join-Path $buildRoot 'build_regression.log'

try {
    Start-Transcript -LiteralPath $logPath -Append | Out-Null
    $transcriptStarted = $true

    if (Test-Path -LiteralPath $driveRoot) {
        throw 'T: 已被占用。请释放 T: 后重新运行脚本。'
    }
    & $subst $drive $downloadRoot
    if ($LASTEXITCODE -ne 0) {
        throw "无法建立 ASCII 路径映射 $drive -> $downloadRoot"
    }
    $mountedByScript = $true

    $asciiProjectRoot = Join-Path $driveRoot 'TVBoxCore-src'
    $asciiMisaTvRoot = Join-Path $driveRoot 'MisaTV-main'
    $asciiToolchainRoot = 'C:\BuildTools\TVBoxCoreValidation-20261128'
    $asciiFlutterRoot = 'C:\BuildTools\misatv-sdk\flutter'
    $nugetRoot = 'C:\BuildTools\nuget'
    $nugetExe = Join-Path $nugetRoot 'nuget.exe'
    $cmake = Join-Path $asciiToolchainRoot 'cmake\cmake-4.5.1-windows-x86_64\bin\cmake.exe'
    $ctest = Join-Path $asciiToolchainRoot 'cmake\cmake-4.5.1-windows-x86_64\bin\ctest.exe'
    $ninja = Join-Path $asciiToolchainRoot 'ninja\ninja.exe'
    $llvmBin = Join-Path $asciiToolchainRoot 'llvm-mingw\llvm-mingw-20261117-ucrt-x86_64\bin'
    $cCompiler = Join-Path $llvmBin 'x86_64-w64-mingw32-clang.exe'
    $cxxCompiler = Join-Path $llvmBin 'x86_64-w64-mingw32-clang++.exe'
    $requiredPaths = @($asciiProjectRoot, $asciiToolchainRoot, $cmake, $ctest, $ninja, $cCompiler, $cxxCompiler)
    if (-not $CoreOnly) { $requiredPaths += @($asciiMisaTvRoot, $asciiFlutterRoot, $nugetExe) }
    foreach ($path in $requiredPaths) {
        if (-not (Test-Path -LiteralPath $path)) {
            throw "构建依赖不存在：$path"
        }
    }
    $coreBuildRoot = Join-Path $asciiProjectRoot 'build\oneclick-release'
    $coreBin = Join-Path $coreBuildRoot 'bin'
    $misaRuntime = Join-Path $asciiMisaTvRoot 'runtime'

    if (-not $CoreOnly) {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (-not (Test-Path -LiteralPath $vswhere)) {
            throw '缺少 Visual Studio Build Tools 的 vswhere.exe。需包含 C++ x64/x86 工具和 Windows SDK。'
        }
        $registeredVsRoots = & $vswhere -all -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        $registeredVsRoot = $registeredVsRoots | Where-Object { Test-Path -LiteralPath (Join-Path $_ 'VC\Tools\MSVC') } | Select-Object -First 1
        if (-not $registeredVsRoot) {
            throw 'vswhere 未找到可用的 MSVC C++ 工具链。'
        }
    }

    Write-Host '[1/6] 配置 TVBoxCore Release'
    & $cmake --fresh -S $asciiProjectRoot -B $coreBuildRoot -G Ninja `
        "-DCMAKE_MAKE_PROGRAM=$ninja" `
        "-DCMAKE_C_COMPILER=$cCompiler" `
        "-DCMAKE_CXX_COMPILER=$cxxCompiler" `
        '-DCMAKE_BUILD_TYPE=Release' `
        '-DTVBOX_HTTP_BACKEND=winhttp' `
        '-DTVBOX_BUILD_TESTS=ON'
    if ($LASTEXITCODE -ne 0) { throw 'TVBoxCore CMake 配置失败。' }

    Write-Host '[2/6] 编译 TVBoxCore DLL 和测试程序'
    & $cmake --build $coreBuildRoot --config Release --parallel
    if ($LASTEXITCODE -ne 0) { throw 'TVBoxCore 编译失败。' }

    $readobj = Join-Path $llvmBin 'llvm-readobj.exe'
    $builtDll = Join-Path $coreBin 'TVBoxCore.dll'
    foreach ($binary in Get-ChildItem -LiteralPath $coreBin -File | Where-Object { $_.Name -in @('TVBoxCore.dll', 'tvbox_c_api_smoke.exe', 'tvbox_dns_message_probe.exe', 'tvbox_dex_inventory.exe', 'spider_contract_probe.exe') }) {
        $imports = & $readobj --coff-imports $binary.FullName
        if ($LASTEXITCODE -ne 0 -or ($imports -match 'Name: (libc[+][+]|libunwind)[.]dll')) {
            throw "Static runtime verification failed: $($binary.Name)"
        }
    }
    Write-Host '[3/6] 运行 C API 回归测试'
    & $ctest --test-dir $coreBuildRoot --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw 'TVBoxCore CTest 未通过。' }

    if ($CoreOnly) {
        $coreHash = (Get-FileHash -LiteralPath (Join-Path $coreBin 'TVBoxCore.dll') -Algorithm SHA256).Hash
        Write-Host "TVBoxCore DLL 构建完成：$(Join-Path $coreBin 'TVBoxCore.dll')"
        Write-Host "TVBoxCore.dll SHA256：$coreHash"
        Write-Host "构建日志：$logPath"
        return
    }

    Write-Host '[4/6] 更新 MisaTV Windows 运行时核心'
    New-Item -ItemType Directory -Path $misaRuntime -Force | Out-Null
    Copy-Item -LiteralPath $builtDll -Destination $misaRuntime -Force

    Write-Host '[5/6] 构建 MisaTV Windows Release'
    $env:FLUTTER_ROOT = $asciiFlutterRoot
    $env:Path = "$nugetRoot;$asciiFlutterRoot\bin;$env:Path"
    Push-Location $asciiMisaTvRoot
    try {
        & (Join-Path $asciiFlutterRoot 'bin\flutter.bat') pub get --offline --enforce-lockfile
        if ($LASTEXITCODE -ne 0) { throw 'MisaTV 离线依赖路径更新失败。' }
        $pluginCmake = Join-Path $asciiMisaTvRoot 'windows\flutter\ephemeral\.plugin_symlinks\flutter_inappwebview_windows\windows\CMakeLists.txt'
        $pluginConfig = Get-Content -LiteralPath $pluginCmake -Raw
        $packagesRoot = Join-Path $asciiMisaTvRoot 'build\windows\x64\packages'
        $packages = @(
            @{ Name = 'Microsoft.Windows.ImplementationLibrary'; Variable = 'WIL_VERSION' },
            @{ Name = 'Microsoft.Web.WebView2'; Variable = 'WEBVIEW_VERSION' },
            @{ Name = 'nlohmann.json'; Variable = 'NLOHMANN_JSON' }
        )
        foreach ($package in $packages) {
            $versionMatch = [regex]::Match($pluginConfig, ('set\(\s*{0}\s+"([^"]+)"\s*\)' -f $package.Variable))
            if (-not $versionMatch.Success) { throw "无法读取插件依赖版本：$($package.Name)" }
            & $nugetExe install $package.Name -Version $versionMatch.Groups[1].Value -ExcludeVersion -OutputDirectory $packagesRoot -NonInteractive
            if ($LASTEXITCODE -ne 0) { throw "NuGet 依赖准备失败：$($package.Name)" }
        }
        & (Join-Path $asciiFlutterRoot 'bin\flutter.bat') build windows --release --no-pub --dart-define=MISA_ONLINE_UPDATE_CHECKS=false
        if ($LASTEXITCODE -ne 0) { throw 'MisaTV Flutter Windows Release 构建失败。' }
    } finally {
        Pop-Location
    }

    $misaRelease = Join-Path $asciiMisaTvRoot 'build\windows\x64\runner\Release'
    Copy-Item -LiteralPath $builtDll -Destination $misaRelease -Force

    Write-Host '[6/6] 校验最终客户端'
    $exe = Join-Path $misaRelease 'MisaTV.exe'
    $builtDll = Join-Path $coreBin 'TVBoxCore.dll'
    $packagedDll = Join-Path $misaRelease 'TVBoxCore.dll'
    if (-not (Test-Path -LiteralPath $exe)) { throw "MisaTV.exe 缺失：$exe" }
    $builtHash = (Get-FileHash -LiteralPath $builtDll -Algorithm SHA256).Hash
    $packagedHash = (Get-FileHash -LiteralPath $packagedDll -Algorithm SHA256).Hash
    if ($builtHash -ne $packagedHash) { throw 'MisaTV 发布目录中的 TVBoxCore.dll 与本次构建结果不一致。' }

    Write-Host "构建完成：$exe"
    Write-Host "TVBoxCore.dll SHA256：$builtHash"
    Write-Host "构建日志：$logPath"
    exit 0
} catch {
    Write-Error $_ -ErrorAction Continue
    if ($transcriptStarted) { Write-Host "构建失败，日志：$logPath" }
    exit 1
} finally {
    if ($transcriptStarted) {
        try { Stop-Transcript | Out-Null } catch {}
    }
    if ($mountedByScript) {
        & $subst $drive /d | Out-Null
    }
}
