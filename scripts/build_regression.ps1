[CmdletBinding()]
param(
    [switch]$CoreOnly,
    [ValidateSet('winhttp', 'curl')]
    [string]$HttpBackend = 'winhttp',
    [string]$BuildRoot = '',
    [string]$PublishDir = '',
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'

$projectRoot = Split-Path -Parent $PSScriptRoot
$transcriptStarted = $false
$outputRoot = Join-Path $projectRoot 'build'
New-Item -ItemType Directory -Path $outputRoot -Force | Out-Null
$logPath = Join-Path $outputRoot ("build_regression{0}.log" -f $(if ($HttpBackend -eq 'curl') { '-curl' } else { '' }))

# -HttpBackend curl 构建到独立目录（默认 build/curl-backend），不触碰默认 winhttp 构建与交付物。
# 显式传入的 -BuildRoot 原样使用；默认值一律基于 $projectRoot 的绝对路径。
if (-not $BuildRoot) {
    if ($HttpBackend -eq 'curl') { $BuildRoot = Join-Path $projectRoot 'build\curl-backend' }
    else { $BuildRoot = Join-Path $projectRoot 'build\iyouhun-native-isolated-make' }
}

if (!$PublishDir) { $PublishDir = Join-Path $outputRoot 'oneclick-release\bin' }
$coreBuildRoot = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildRoot)
$publish = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($PublishDir).TrimEnd('\', '/')
$coreBin = Join-Path $coreBuildRoot 'bin'
if ($coreBin -eq $publish -or $coreBin -eq (Join-Path $outputRoot 'oneclick-release\bin')) {
    throw '构建目录与发布目录必须分离，避免在回归前覆盖交付 DLL。'
}
if ($SkipTests -and !$CoreOnly -and $HttpBackend -eq 'winhttp') {
    throw '跳过测试时不能发布，请指定 -CoreOnly。'
}

try {
    Start-Transcript -LiteralPath $logPath -Append | Out-Null
    $transcriptStarted = $true
    $cache = Join-Path $coreBuildRoot 'CMakeCache.txt'
    $cmake = (Get-Command cmake.exe).Source
    $ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
    # Pin the release profile on every invocation, including previously configured SDK builds.
    $configArgs = @('-S', $projectRoot, '-B', $coreBuildRoot, '-DCMAKE_BUILD_TYPE=Release',
                    '-DTVBOX_BUILD_TESTS=ON', "-DTVBOX_HTTP_BACKEND=$HttpBackend",
                    '-DTVBOX_UNICORN_ROOT:PATH=', '-DTVBOX_ENABLE_PYTHON=OFF', '-DTVBOX_ENABLE_JSAPI=OFF',
                    '-DCMAKE_C_FLAGS_RELEASE:STRING=-Oz -DNDEBUG -ffunction-sections -fdata-sections',
                    '-DCMAKE_CXX_FLAGS_RELEASE:STRING=-Oz -DNDEBUG -ffunction-sections -fdata-sections')
    if ($HttpBackend -eq 'curl') {
        $configArgs += "-DTVBOX_HTTP_DEPS_ROOT=$(Join-Path $outputRoot 'third-party')"
    }
    if (Test-Path -LiteralPath $cache) {
        $compiler = (Select-String -LiteralPath $cache -Pattern '^CMAKE_CXX_COMPILER:[^=]+=(.+)$').Matches[0].Groups[1].Value
        $llvmBin = Split-Path $compiler
    } else {
        # Keep -B identical on the first run and subsequent cached builds.
        $llvmBin = Split-Path (Get-Command clang++.exe).Source
        $make = Join-Path $llvmBin 'mingw32-make.exe'
        if (Test-Path -LiteralPath $make) {
            $configArgs += @('-G', 'MinGW Makefiles', "-DCMAKE_MAKE_PROGRAM=$make")
        } else {
            $configArgs += @('-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$((Get-Command ninja.exe).Source)")
        }
        $configArgs += @("-DCMAKE_C_COMPILER=$(Join-Path $llvmBin 'clang.exe')",
                         "-DCMAKE_CXX_COMPILER=$(Join-Path $llvmBin 'clang++.exe')")
    }
    $env:Path = "$llvmBin;$env:Path"
    Write-Host "[1/3] 配置 TVBoxCore Release ($HttpBackend) -> $coreBuildRoot"
    & $cmake @configArgs
    if ($LASTEXITCODE -ne 0) { throw 'TVBoxCore CMake 配置失败。' }
    Write-Host '[2/3] 编译 TVBoxCore DLL 和测试程序'
    & $cmake --build $coreBuildRoot --config Release --parallel 8
    if ($LASTEXITCODE -ne 0) { throw 'TVBoxCore 编译失败。' }

    # 分发合规：静态链接的第三方组件必须随产物声明许可（THIRD-PARTY-NOTICES.md）。
    $notices = Join-Path $projectRoot 'THIRD-PARTY-NOTICES.md'
    if (-not (Test-Path -LiteralPath $notices)) {
        throw "缺少 $notices：TVBoxCore.dll 静态包含 OpenSSL/libcurl/zlib/LibTomMath/Lexbor，分发必须随附该声明。"
    }

    $readobj = Join-Path $llvmBin 'llvm-readobj.exe'
    $builtDll = Join-Path $coreBin 'TVBoxCore.dll'
    foreach ($binary in Get-ChildItem -LiteralPath $coreBin -File | Where-Object { $_.Extension -in @('.exe', '.dll') }) {
        $imports = & $readobj --coff-imports $binary.FullName
        if ($binary.Name -eq 'TVBoxCore.dll') {
            $systemDlls = @('kernel32.dll', 'winhttp.dll', 'shlwapi.dll', 'ws2_32.dll', 'crypt32.dll',
                            'bcrypt.dll', 'shell32.dll', 'normaliz.dll', 'advapi32.dll', 'iphlpapi.dll',
                            'user32.dll', 'ucrtbase.dll', 'ntdll.dll')
            $names = @($imports | ForEach-Object { if ($_ -match '^\s*Name:\s+(\S+)\s*$') { $Matches[1] } })
            if ('kernel32.dll' -notin $names) { throw 'Cannot verify TVBoxCore.dll import table.' }
            foreach ($name in $names) {
                if ($name -notin $systemDlls -and $name -notmatch '^api-ms-win-(crt|core)-[a-z0-9-]+[.]dll$') {
                    throw "Single-DLL release: unexpected dependency: $name"
                }
            }
            Write-Host "TVBoxCore: $($binary.Length) bytes, Windows imports only"
        }
        if ($binary.Name -eq 'tvbox_runtime_methods_probe.exe' -and
            ($imports -match 'Name: (jvm|java|jli|python[0-9_]*[dt]?)[.]dll')) {
            throw "$($binary.Name) must run without a Java or Python runtime."
        }
        if ($LASTEXITCODE -ne 0 -or ($imports -match 'Name: (libc[+][+]|libunwind)[.]dll')) {
            throw "Static runtime verification failed: $($binary.Name)"
        }
        # 第三方 DLL 断言：静态链接必须成立，任何 libcurl/libssl/libcrypto/zlib 动态依赖都是错误。
        if ($imports -match 'Name: (libcurl|libssl|libcrypto|zlib1?)[^ ]*[.]dll') {
            throw "$($binary.Name) imports a third-party DLL (libcurl/libssl/libcrypto/zlib must be static)."
        }
        if ($HttpBackend -eq 'curl') {
            if ($imports -match 'Name: WINHTTP[.]dll') {
                throw "$($binary.Name) imports WINHTTP.dll in a curl-backend build."
            }
        }
    }
    if (!(Test-Path -LiteralPath $builtDll -PathType Leaf)) { throw "Missing $builtDll" }
    $exports = & $readobj --coff-exports $builtDll
    $count = ([regex]::Matches(($exports -join "`n"), 'Name: (tvbox_\w+)')).Count
    if ($LASTEXITCODE -ne 0 -or $count -lt 36) { throw "Invalid TVBoxCore exports: $count" }
    Write-Host "TVBoxCore exports: $count tvbox_* symbols"
    if ($SkipTests) {
        Write-Host '[3/3] 跳过测试，不发布。'
    } elseif ($HttpBackend -ne 'curl') {
        Write-Host '[3/3] 运行 C API 回归测试'
        $testTemp = Join-Path $coreBuildRoot 'test-temp'
        New-Item -ItemType Directory -Path $testTemp -Force | Out-Null
        $env:TEMP = $testTemp
        $env:TMP = $testTemp
        & $ctest --test-dir $coreBuildRoot --output-on-failure --no-tests=error
        if ($LASTEXITCODE -ne 0) { throw 'TVBoxCore CTest 未通过。' }
    } else {
        # curl 变体不进默认 CTest：传输类断言硬编码 WinHTTP 错误文案（R30-BACKEND-AUDIT §3.5）。
        Write-Host '[3/3] curl 变体跳过 CTest（传输类断言是 WinHTTP 专属），仅做构建与导入/导出断言'
    }

    if (!$CoreOnly -and !$SkipTests -and $HttpBackend -eq 'winhttp') {
        New-Item -ItemType Directory -Path $publish -Force | Out-Null
        # Stage and verify each file before replacement. Replace the core last.
        foreach ($source in @($notices, $builtDll)) {
            $dest = Join-Path $publish (Split-Path $source -Leaf)
            $expected = (Get-FileHash -LiteralPath $source).Hash
            if ((Test-Path -LiteralPath $dest -PathType Leaf) -and (Get-FileHash -LiteralPath $dest).Hash -eq $expected) {
                Write-Host "Unchanged: $dest SHA256=$expected"
                continue
            }
            $tempFile = Join-Path $publish ([IO.Path]::GetRandomFileName())
            try {
                Copy-Item -LiteralPath $source -Destination $tempFile
                if ((Get-FileHash -LiteralPath $tempFile).Hash -ne $expected) { throw "Copy mismatch: $source" }
                if (Test-Path -LiteralPath $dest -PathType Leaf) {
                    [IO.File]::Replace($tempFile, $dest, "$dest.previous")
                } else {
                    [IO.File]::Move($tempFile, $dest)
                }
                if ((Get-FileHash -LiteralPath $dest).Hash -ne $expected) { throw "Publish mismatch: $dest" }
                Write-Host "Published: $dest SHA256=$expected"
            } finally {
                if (Test-Path -LiteralPath $tempFile -PathType Leaf) { Remove-Item -LiteralPath $tempFile }
            }
        }
    } else {
        Write-Host "Not published: $builtDll SHA256=$((Get-FileHash -LiteralPath $builtDll).Hash)"
    }
} catch {
    Write-Error $_ -ErrorAction Continue
    exit 1
} finally {
    if ($transcriptStarted) { Stop-Transcript | Out-Null }
}
