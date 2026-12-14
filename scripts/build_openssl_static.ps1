# Static OpenSSL 3.5.10 (Apache-2.0) for the libcurl HTTP backend.
#
# Toolchain: llvm-mingw (clang 23, UCRT, x86_64-w64-windows-gnu) + portable Strawberry
# Perl.  Nothing is installed system-wide: Perl is unpacked under build/tools and the
# OpenSSL source under build/third-party/src (scripts/fetch_http_backend_deps.py).
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_openssl_static.ps1 [-Clean]
# Optional: -ToolchainBin <llvm-mingw bin>  -PerlDir <portable Perl root>  -Jobs <n>
#
# Target/feature choices (full rationale: build/source-analysis/iyouhun-goal/handoff/R30-CURL-BACKEND.md):
#   * mingw64: plain "mingw" forces -m32, which cannot link into a 64-bit UCRT DLL.
#   * no-asm: perlasm/NASM is an avoidable failure source with llvm-mingw; OpenSSL
#     then uses its portable C implementations (bn_ops=SIXTY_FOUR_BIT).
#   * no-shared no-apps no-tests no-legacy no-docs: only libssl.a + libcrypto.a.
#   * The mingw64 target inherits BASE_unix, so `--prefix` selects the unix-style
#     makefile template.  Two of its assumptions do not hold on a bare Windows host:
#       - Configurations/unix-checker.pm refuses a native Perl  -> CONFIGURE_INSERVE
#         workaround: CONFIGURE_INSIST=1 (paths only, and we still see TARGET);
#       - the recipe calls `rm -f`/`rm -rf`                    -> nothing in the
#         toolchain provides `rm`, so PATH gets a tiny shim for `rm` only, while
#         AR/RANLIB point at Strawberry's MSYS2 `ar`/`ranlib` (both driven by
#         llvm-mingw through env vars, verified to archive clang -m64 objects and
#         to link cleanly with clang -static).
param(
    [string]$OpenSslSrc = "",
    [string]$InstallDir = "",
    [string]$PerlDir = "",
    [string]$ToolchainBin = "",
    [int]$Jobs = 8,
    [switch]$Clean
)
$ErrorActionPreference = 'Stop'

$repo = Split-Path -Parent $PSScriptRoot
if (-not $OpenSslSrc)  { $OpenSslSrc  = Join-Path $repo 'build\third-party\src\openssl-3.5.10' }
if (-not $InstallDir)  { $InstallDir  = Join-Path $repo 'build\third-party\openssl' }
if (-not $PerlDir)     { $PerlDir     = Join-Path $repo 'build\tools\strawberry-perl' }
if (-not $ToolchainBin) {
    # Auto-detect: prefer the compiler already on PATH (same one the main build uses),
    # then the WinGet llvm-mingw package.  No hard-coded user path.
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

$perl    = Join-Path $PerlDir 'perl\bin\perl.exe'
$cc      = Join-Path $ToolchainBin 'clang.exe'
$make    = Join-Path $ToolchainBin 'mingw32-make.exe'
$unixBin = Join-Path $PerlDir 'c\bin'      # MSYS2 ar/ranlib only (never on PATH: see below)
foreach ($tool in @($perl, $cc, $make, (Join-Path $unixBin 'ar.exe'), (Join-Path $unixBin 'ranlib.exe'))) {
    if (-not (Test-Path -LiteralPath $tool)) { throw "missing tool: $tool" }
}

$buildDir = Join-Path $repo 'build\third-party\build\openssl'
if ($Clean -and (Test-Path -LiteralPath $buildDir)) { Remove-Item -LiteralPath $buildDir -Recurse -Force }
if (-not (Test-Path -LiteralPath (Join-Path $buildDir 'Configure'))) {
    New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
    & robocopy $OpenSslSrc $buildDir /E /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy failed: $LASTEXITCODE" }   # 0-7 = success
    if (-not (Test-Path -LiteralPath (Join-Path $buildDir 'Configure'))) {
        throw "source copy incomplete: $buildDir\Configure missing"
    }
}

# ---- rm shim ---------------------------------------------------------------
# The unix-style makefile also calls `chmod a+x ...` to make two helper scripts
# (util/wrap.pl, util/shlib_wrap.sh) executable.  Neither is used: the static build
# only needs Configuration (already done) and `make build_libs`.  Both are staged
# as no-ops here instead of pulling in MSYS2/coreutils.
$shimDir = Join-Path $repo 'build\tools\bin'
New-Item -ItemType Directory -Force -Path $shimDir | Out-Null
$rmPs1 = Join-Path $shimDir 'rm.ps1'
if (-not (Test-Path -LiteralPath $rmPs1)) {
    Set-Content -LiteralPath $rmPs1 -Encoding utf8 -Value @'
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Paths)
$recursive = (($Paths | Where-Object { $_ -match '^-[A-Za-z]+$' }) -join '') -match 'r'
$exit = 0
foreach ($t in ($Paths | Where-Object { $_ -notmatch '^-[A-Za-z]+$' })) {
    $t = $t -replace '/', '\'
    if (-not (Test-Path -LiteralPath $t)) { continue }        # -f semantics
    try {
        if ((Get-Item -LiteralPath $t -Force).PSIsContainer) {
            if (-not $recursive) { throw "cannot remove directory '$t'" }
            Remove-Item -LiteralPath $t -Recurse -Force
        } else {
            Remove-Item -LiteralPath $t -Force
        }
    } catch { Write-Error "rm: $_"; $exit = 1 }
}
exit $exit
'@
}
$chmodPs1 = Join-Path $shimDir 'chmod.ps1'
if (-not (Test-Path -LiteralPath $chmodPs1)) {
    Set-Content -LiteralPath $chmodPs1 -Encoding utf8 -Value @'
# Windows has no POSIX mode bits; the generated helper scripts are never executed by
# the static library build, so this is a no-op that only validates its arguments.
if ($args.Count -eq 0) { Write-Error 'chmod: missing mode'; exit 1 }
exit 0
'@
}
# .bat wrappers are enough: mingw32-make runs recipes through the Windows command
# interpreter, so `rm -f x` resolves to rm.bat via PATHEXT.
Set-Content -LiteralPath (Join-Path $shimDir 'rm.bat') -Encoding ascii `
    -Value '@powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0rm.ps1" %*'
Set-Content -LiteralPath (Join-Path $shimDir 'chmod.bat') -Encoding ascii `
    -Value '@powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0chmod.ps1" %*'

# ---- toolchain selection ---------------------------------------------------
# OpenSSL's 10-main.conf hard-codes CC=gcc/AR=ar/RC=windres and only lets the
# environment override them when no cygwin-like environment is detected:
#   * no MSYSTEM / CROSS_COMPILE, and
#   * the cygwin-only `uname` is not on PATH, and
#   * no MSYS2-style Perl is found (MSYS2 Perl lives at /usr/bin/perl).
# Strawberry's MSYS2 helper dir (c\bin) therefore stays OFF the PATH; its ar/ranlib
# are wired in explicitly.  Tool paths use forward slashes so the generated makefile
# stays shell friendly.
function To-Posix([string]$path) { return $path -replace '\\', '/' }
$unameOnPath = ($env:PATH -split ';') | Where-Object { $_ -and (Test-Path -LiteralPath (Join-Path $_ 'uname.exe')) }
if ($unameOnPath) { throw "an MSYS2/cygwin uname.exe is on PATH ($unameOnPath); it disables the env CC override" }

$env:CC         = To-Posix $cc
$env:AR         = To-Posix (Join-Path $unixBin 'ar.exe')
$env:RANLIB     = To-Posix (Join-Path $unixBin 'ranlib.exe')
$env:RC         = To-Posix (Join-Path $ToolchainBin 'llvm-windres.exe')
$env:PERL       = To-Posix $perl
$env:CONFIGURE_CHECKER_WARN = '1'
$env:CONFIGURE_INSIST = '1'      # native Perl produces `F:\...`; see header
foreach ($stale in @('CROSS_COMPILE', 'MSYSTEM', 'MSYS2_ARG_CONV_EXCL', 'MAKEFLAGS', 'MAKE')) {
    Remove-Item "Env:$stale" -ErrorAction SilentlyContinue
}
$env:MAKE = To-Posix $make
# Keep the OS directories on PATH (the rm shim needs powershell.exe from
# System32\WindowsPowerShell while `make` recurses with a child environment).
$env:PATH = "$ToolchainBin;$(Join-Path $PerlDir 'perl\bin');$shimDir;$env:SystemRoot\System32\WindowsPowerShell\v1.0;$env:SystemRoot\System32"

Push-Location $buildDir
try {
    Remove-Item -LiteralPath 'configdata.pm', 'Makefile.in', 'Makefile' -Force -ErrorAction SilentlyContinue
    $configure = @(
        'mingw64', 'no-shared', 'no-tests', 'no-apps', 'no-asm', 'no-legacy',
        'no-docs', 'no-engine', 'no-module',
        "--prefix=$(To-Posix $InstallDir)",
        "--openssldir=$(To-Posix $InstallDir)/ssl"
    )
    Write-Host "perl Configure $($configure -join ' ')"
    # NOTE: do not merge stderr into the output stream -- native stderr lines would
    # become terminating NativeCommandError records.  Success is judged by Makefile.
    & $perl Configure @configure
    if (-not (Test-Path -LiteralPath 'Makefile')) { throw "Configure did not produce a Makefile" }
    Select-String -Path 'configdata.pm' -Pattern '^\s+"(CC|AR|RANLIB|RC)" =>' |
        ForEach-Object { Write-Host ("  " + $_.Line.Trim()) }

    $ErrorActionPreference = 'Continue'
    & $make -j $Jobs build_libs 2>&1 | Tee-Object -FilePath (Join-Path $PWD 'build.log')
    $makeExit = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($makeExit -ne 0) { throw "make failed: $makeExit (see $buildDir\build.log)" }
} finally {
    Pop-Location
}

# ---- staging ---------------------------------------------------------------
# `make install_sw` is not used: its recipes are POSIX shell idiom (`[ -n x ] || (...)`,
# `set -e; for i in ...; do cp; chmod; mv; done`, `basename`, `chmod`) and no sh is
# available on this host.  The static libraries plus public headers are exactly what
# libcurl's CMake needs, so they are copied directly (zero build-time drift: the
# files are the same ones `make` just produced).
$libOut = Join-Path $InstallDir 'lib'
New-Item -ItemType Directory -Force -Path $libOut, (Join-Path $InstallDir 'include\openssl') | Out-Null
foreach ($lib in @('libcrypto.a', 'libssl.a')) {
    $src = Join-Path $buildDir $lib
    if (-not (Test-Path -LiteralPath $src)) { throw "missing built archive: $src" }
    Copy-Item -LiteralPath $src -Destination (Join-Path $libOut $lib) -Force
}
foreach ($dir in @((Join-Path $buildDir 'include\openssl'), (Join-Path $buildDir '\include\openssl'))) {
    if (-not (Test-Path -LiteralPath $dir)) { continue }
    Get-ChildItem -LiteralPath $dir -Filter '*.h' | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $InstallDir 'include\openssl') -Force
    }
}
# lib64 is the directory name the mingw64 target uses for `libdir`; keep it as an
# alias so a plain `find_package(OpenSSL)` that probes lib64 also resolves.
$lib64 = Join-Path $InstallDir 'lib64'
New-Item -ItemType Directory -Force -Path $lib64 | Out-Null
foreach ($lib in @('libcrypto.a', 'libssl.a')) {
    Copy-Item -LiteralPath (Join-Path $libOut $lib) -Destination (Join-Path $lib64 $lib) -Force
}

Write-Host "OpenSSL staged to $InstallDir"
Get-ChildItem $libOut | Select-Object Name, Length
Write-Host ("headers: " + (Get-ChildItem (Join-Path $InstallDir 'include\openssl') -Filter *.h).Count)
