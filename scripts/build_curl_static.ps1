# Static libcurl 8.23.0 (curl license) with the OpenSSL TLS backend and zlib.
#
# Why OpenSSL and not the default Schannel: this host's Schannel/SSPI handle
# acquisition fails (SEC_E_NO_CREDENTIALS / ERROR_NO_SUCH_LOGON_SESSION), and
# libcurl's Schannel backend goes through exactly that code path.  OpenSSL works
# in-process without an SSPI logon session.
#
# Why zlib: the Java bridge adds `Accept-Encoding: gzip` to every request
# (src/runtime/java_net_crypto.cpp).  A zlib-less libcurl cannot decode the answer
# and fails the transfer with CURLE_BAD_CONTENT_ENCODING (61).
#
# zlib source: the archive the repository's own CMake FetchContent build produces
# (build/*/‌_deps/zlib-build/libzs.a, fixed zlib 1.3.2 with URL_HASH), or -ZlibDir
# for a prebuilt zlib.  It is built at configure time by the top-level project with
# exactly this toolchain, so the objects already match.
#
# Output: build/third-party/curl/{include,lib/libcurl.a}
# Prereq: scripts/build_openssl_static.ps1 has installed build/third-party/openssl.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_curl_static.ps1 [-Clean]
# Optional: -ToolchainBin <llvm-mingw bin>  -CMake <cmake.exe>  -Jobs <n>
param(
    [string]$CurlSrc = "",
    [string]$InstallDir = "",
    [string]$OpenSslDir = "",
    [string]$ToolchainBin = "",
    [string]$CMake = "",
    [string]$ZlibDir = "",
    [int]$Jobs = 8,
    [switch]$Clean
)
$ErrorActionPreference = 'Stop'

$repo = Split-Path -Parent $PSScriptRoot
if (-not $CurlSrc)     { $CurlSrc     = Join-Path $repo 'build\third-party\src\curl-8.23.0' }
if (-not $InstallDir)  { $InstallDir  = Join-Path $repo 'build\third-party\curl' }
if (-not $OpenSslDir)  { $OpenSslDir  = Join-Path $repo 'build\third-party\openssl' }
if (-not $ToolchainBin) {
    # Auto-detect: prefer the compiler already on PATH (that is the one the main
    # build uses), then the WinGet llvm-mingw package.  No hard-coded user path.
    $clangCmd = Get-Command clang.exe -ErrorAction SilentlyContinue
    if ($clangCmd) {
        $ToolchainBin = Split-Path -Parent $clangCmd.Source
    } else {
        $found = Get-ChildItem (Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Packages') -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -like 'MartinStorsjo.LLVM-MinGW*' } |
            ForEach-Object { Get-ChildItem $_.FullName -Directory -ErrorAction SilentlyContinue } |
            Where-Object { $_.Name -like 'llvm-mingw-*-ucrt-x86_64' } |
            ForEach-Object { Join-Path $_.FullName 'bin' } |
            Where-Object { Test-Path -LiteralPath (Join-Path $_ 'clang.exe') } |
            Select-Object -First 1
        if (-not $found) { throw 'llvm-mingw not found; pass -ToolchainBin <dir with clang.exe/mingw32-make.exe>' }
        $ToolchainBin = $found
    }
}
if (-not $CMake) {
    $cmakeCmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($cmakeCmd) {
        $CMake = $cmakeCmd.Source
    } else {
        foreach ($candidate in @((Join-Path $env:ProgramFiles 'CMake\bin\cmake.exe'),
                                 (Join-Path $env:LOCALAPPDATA 'Programs\CMake\bin\cmake.exe'))) {
            if (Test-Path -LiteralPath $candidate) { $CMake = $candidate; break }
        }
        if (-not $CMake) { throw 'cmake.exe not found; pass -CMake <path>' }
    }
}
$cmake = $CMake
foreach ($tool in @($cmake, (Join-Path $ToolchainBin 'clang.exe'), (Join-Path $ToolchainBin 'mingw32-make.exe'))) {
    if (-not (Test-Path -LiteralPath $tool)) { throw "missing tool: $tool" }
}
foreach ($lib in @('libssl.a', 'libcrypto.a')) {
    $candidates = @((Join-Path $OpenSslDir "lib\$lib"), (Join-Path $OpenSslDir "lib64\$lib"))
    if (-not ($candidates | Where-Object { Test-Path -LiteralPath $_ })) {
        throw "OpenSSL static lib missing: run scripts/build_openssl_static.ps1 first ($lib)"
    }
}

# ---- zlib ------------------------------------------------------------------
function Find-ZlibBuild([string]$root) {
    Get-ChildItem $root -Directory -ErrorAction SilentlyContinue |
        ForEach-Object { Join-Path $_.FullName '_deps\zlib-build' } |
        Where-Object { (Test-Path -LiteralPath (Join-Path $_ 'libzs.a')) -and (Test-Path -LiteralPath (Join-Path $_ 'zconf.h')) } |
        ForEach-Object { Get-Item -LiteralPath (Join-Path $_ 'libzs.a') }
}
if (-not $ZlibDir) {
    # Prefer the published build (the one whose DLL ships), then any other build tree.
    $preferred = @('oneclick-release', 'iyouhun-native-isolated-make')
    $lib = $null
    foreach ($name in $preferred) {
        $lib = Find-ZlibBuild (Join-Path $repo "build\$name") | Select-Object -First 1
        if ($lib) { break }
    }
    if (-not $lib) { $lib = Find-ZlibBuild (Join-Path $repo 'build') | Select-Object -First 1 }
    if (-not $lib) {
        throw @'
zlib static archive (libzs.a) not found under build\*\   _deps\zlib-build.
Build it first (no network needed once the sources are cached):
  cmake -S . -B build\curl-backend -G "MinGW Makefiles" ... -DTVBOX_BUILD_TESTS=OFF
(newer CMake also understands: cmake --build <dir> --target zs)
or pass -ZlibDir <dir containing libzs.a and zconf.h>.
'@
    }
    $ZlibDir = $lib.Directory.FullName
}
$zlibLib = Join-Path $ZlibDir 'libzs.a'
$zconf = Join-Path $ZlibDir 'zconf.h'
# zlib.h comes from the FetchContent source; it lives next to the build dir when
# they belong to the same build tree, otherwise the top-level cache records it
# (FETCHCONTENT_SOURCE_DIR_ZLIB) because sources are cached outside build/.
$zlibSrcInc = Join-Path (Split-Path -Parent $ZlibDir) 'zlib-src'
if (-not (Test-Path -LiteralPath (Join-Path $zlibSrcInc 'zlib.h'))) {
    $buildRoot = Split-Path -Parent (Split-Path -Parent $ZlibDir)
    $cache = Join-Path $buildRoot 'CMakeCache.txt'
    if (Test-Path -LiteralPath $cache) {
        $match = Select-String -LiteralPath $cache -Pattern '^FETCHCONTENT_SOURCE_DIR_ZLIB:[^=]+=(.+)$' |
            Select-Object -First 1
        if ($match -and (Test-Path -LiteralPath (Join-Path $match.Matches[0].Groups[1].Value.Trim() 'zlib.h'))) {
            $zlibSrcInc = $match.Matches[0].Groups[1].Value.Trim()
        }
    }
}
if (-not (Test-Path -LiteralPath $zlibLib)) { throw "missing zlib archive: $zlibLib" }
if (-not (Test-Path -LiteralPath $zconf)) { throw "missing generated zconf.h: $zconf" }
if (-not (Test-Path -LiteralPath (Join-Path $zlibSrcInc 'zlib.h'))) {
    throw "missing zlib.h: $zlibSrcInc (expected the FetchContent zlib 1.3.2 source; see scripts/fetch_http_backend_deps.py)"
}
foreach ($lib2 in @('libssl.a', 'libcrypto.a')) {
    if (-not (Test-Path -LiteralPath (Join-Path $OpenSslDir "lib\$lib2"))) { throw "missing OpenSSL archive: $lib2" }
}

$buildDir = Join-Path $repo 'build\third-party\build\curl'
if ($Clean -and (Test-Path -LiteralPath $buildDir)) { Remove-Item -LiteralPath $buildDir -Recurse -Force }

$env:PATH = "$ToolchainBin;$env:PATH"

# Protocol scope: only what the TVBox/Java HTTP stack needs (http/https/file and the
# DNS-over-HTTPS helper).  Everything else is disabled to keep the static archive
# (and therefore TVBoxCore.dll) small.  Schannel/SSPI/WinIDN/nghttp2/libpsl/libssh2
# are all explicitly off, so the only TLS implementation linked in is OpenSSL.
$options = @(
    '-G', 'MinGW Makefiles',
    "-DCMAKE_MAKE_PROGRAM=$((Join-Path $ToolchainBin 'mingw32-make.exe') -replace '\\','/')",
    '-DCMAKE_C_COMPILER=clang',
    '-DCMAKE_BUILD_TYPE=Release',
    "-DCMAKE_INSTALL_PREFIX=$(($InstallDir -replace '\\','/'))",
    # TLS
    '-DCURL_ENABLE_SSL=ON',
    '-DCURL_USE_OPENSSL=ON',
    '-DCURL_USE_SCHANNEL=OFF',
    '-DCURL_WINDOWS_SSPI=OFF',
    "-DOPENSSL_ROOT_DIR=$(($OpenSslDir -replace '\\','/'))",
    "-DOPENSSL_INCLUDE_DIR=$(($OpenSslDir -replace '\\','/'))/include",
    "-DOPENSSL_SSL_LIBRARY=$(($OpenSslDir -replace '\\','/'))/lib/libssl.a",
    "-DOPENSSL_CRYPTO_LIBRARY=$(($OpenSslDir -replace '\\','/'))/lib/libcrypto.a",
    # libraries / tools we do not want
    '-DBUILD_SHARED_LIBS=OFF',
    '-DBUILD_STATIC_LIBS=ON',
    '-DBUILD_CURL_EXE=OFF',
    '-DBUILD_EXAMPLES=OFF',
    '-DCURL_BUILD_EVERYTHING=OFF',
    '-DCURL_DISABLE_INSTALL=OFF',
    '-DCURL_USE_LIBPSL=OFF',
    '-DCURL_USE_LIBSSH2=OFF',
    '-DCURL_USE_LIBSSH=OFF',
    '-DCURL_USE_GSASL=OFF',
    '-DCURL_USE_GSSAPI=OFF',
    '-DUSE_WIN32_LDAP=OFF',
    '-DUSE_LIBIDN2=OFF',
    '-DUSE_WIN32_IDN=OFF',
    '-DUSE_APPLE_IDN=OFF',
    '-DUSE_NGHTTP2=OFF',
    '-DUSE_NGTCP2=OFF',
    '-DUSE_QUICHE=OFF',
    '-DENABLE_ARES=OFF',
    # zlib: required for gzip/deflate responses (Java bridge sends Accept-Encoding: gzip).
    # zlib.h lives in the FetchContent source, zconf.h is generated into the build dir,
    # so both are on the include path (zlib.h includes zconf.h).
    '-DCURL_ZLIB=ON',
    "-DZLIB_INCLUDE_DIR=$(($zlibSrcInc -replace '\\','/'))",
    "-DZLIB_LIBRARY=$(($zlibLib -replace '\\','/'))",
    "-DCMAKE_C_FLAGS=-I$(($ZlibDir -replace '\\','/'))",
    '-DCURL_BROTLI=OFF',
    '-DCURL_ZSTD=OFF',
    '-DCURL_LTO=OFF',
    '-DUSE_HTTPSRR=OFF',
    '-DUSE_ECH=OFF',
    # protocols
    '-DCURL_DISABLE_FTP=ON',
    '-DCURL_DISABLE_DICT=ON',
    '-DCURL_DISABLE_GOPHER=ON',
    '-DCURL_DISABLE_IMAP=ON',
    '-DCURL_DISABLE_LDAP=ON',
    '-DCURL_DISABLE_LDAPS=ON',
    '-DCURL_DISABLE_MQTT=ON',
    '-DCURL_DISABLE_POP3=ON',
    '-DCURL_DISABLE_RTSP=ON',
    '-DCURL_DISABLE_SMTP=ON',
    '-DCURL_DISABLE_TELNET=ON',
    '-DCURL_DISABLE_TFTP=ON',
    '-DCURL_DISABLE_IPFS=ON',
    '-DCURL_DISABLE_SOCKETPAIR=ON'
)

Write-Host "cmake -S $CurlSrc -B $buildDir"
& $cmake -S $CurlSrc -B $buildDir @options
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed: $LASTEXITCODE" }

$config = Get-Content -LiteralPath (Join-Path $buildDir 'lib\curl_config.h') -Raw
foreach ($needle in @('#define USE_OPENSSL 1', '#define CURL_DISABLE_LDAP 1', '#define HAVE_LIBZ 1')) {
    if ($config -notmatch [regex]::Escape($needle)) {
        if ($needle -eq '#define HAVE_LIBZ 1') { throw "curl_config.h missing '$needle' - zlib was not found" }
        throw "curl_config.h missing '$needle' - wrong TLS backend?"
    }
}
if ($config -match 'CURL_USE_SCHANNEL\s+1|#define USE_SCHANNEL 1') { throw "curl configured with Schannel; refusing" }
Write-Host "curl_config.h: USE_OPENSSL=1 HAVE_LIBZ=1 (Schannel absent)"

$ErrorActionPreference = 'Continue'
& $cmake --build $buildDir --config Release --target libcurl_static -- -j $Jobs 2>&1 |
    Tee-Object -FilePath (Join-Path $buildDir 'build.log')
$buildExit = $LASTEXITCODE
$ErrorActionPreference = 'Stop'
if ($buildExit -ne 0) { throw "libcurl build failed: $buildExit (see $buildDir\build.log)" }

& $cmake --install $buildDir 2>&1 | Tee-Object -FilePath (Join-Path $buildDir 'install.log')
if ($LASTEXITCODE -ne 0) { throw "libcurl install failed: $LASTEXITCODE" }

Write-Host "libcurl installed to $InstallDir"
Get-ChildItem -Path $InstallDir -Recurse -Filter '*.a' | Select-Object FullName, Length
