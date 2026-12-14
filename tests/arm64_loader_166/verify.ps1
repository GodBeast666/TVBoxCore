param(
    [string]$PackageName = 'com.fongmi.android.tv',
    [string]$FixtureDir = 'build/source-analysis/iyouhun-goal'
)
$ErrorActionPreference = 'Stop'
$u = "$FixtureDir/arm64-cpu-probe/env/Lib/site-packages/unicorn"
$d = $PSScriptRoot
$work = Join-Path $d ([guid]::NewGuid().ToString('N'))
$originalPath = $env:PATH
New-Item -ItemType Directory -Path $work | Out-Null
try {
    $exe = "$work/check.exe"
    clang++ -O2 -std=c++17 -Wall -Wextra -Werror -Isrc/dex "-I$u/include" src/dex/arm64_loader_io.cpp src/dex/arm64_elf.cpp "$d/check.cpp" "$u/lib/unicorn.dll" -o $exe
    if ($LASTEXITCODE) { throw 'compile failed' }
    $env:PATH = "$(Resolve-Path $u/lib);$originalPath"
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $jar = [IO.Compression.ZipFile]::OpenRead((Resolve-Path "$FixtureDir/future166-config-check/zipcast-cache/files/aowu/woshinidie.jar"))
    try {
        foreach ($name in 'awdm-v8.so','aowunnn.amns') {
            [IO.Compression.ZipFileExtensions]::ExtractToFile($jar.GetEntry($name), "$work/$name")
        }
    } finally { $jar.Dispose() }
    $oracle = "$FixtureDir/amns-reference/root/data/local/tmp/awdatabase.db"
    $inputPath = "$work/aowunnn.amns"
    function Check-Case($name,$source,$cache,$chunk,$expected) {
        Write-Output $name
        & $exe "$work/awdm-v8.so" $source $oracle $PackageName $cache $chunk $expected
        if ($LASTEXITCODE) { throw "case failed: $name (exit $LASTEXITCODE)" }
    }
    Check-Case baseline $inputPath /data/local/tmp 8192 accept
    Check-Case short_reads $inputPath /data/local/other-cache 997 accept
    $data = [IO.File]::ReadAllBytes($inputPath)
    $data[16] = $data[16] -bxor 1
    [IO.File]::WriteAllBytes("$work/changed.amns", $data)
    Check-Case changed_body "$work/changed.amns" /data/local/tmp 8192 reject
    Get-FileHash -Algorithm SHA256 -LiteralPath $oracle | Select-Object -ExpandProperty Hash
} finally {
    $env:PATH = $originalPath
    # Only the explicitly named per-run files and its now-empty directory.
    foreach ($name in 'check.exe','awdm-v8.so','aowunnn.amns','changed.amns') {
        $path = Join-Path $work $name
        if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path }
    }
    [IO.Directory]::Delete($work)
}
