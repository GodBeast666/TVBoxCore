$ErrorActionPreference = 'Stop'
$builder = Join-Path $PSScriptRoot 'build_regression.ps1'

if (-not (Test-Path -LiteralPath $builder)) {
    throw "共享构建脚本不存在：$builder"
}

& powershell.exe -NoProfile -ExecutionPolicy Bypass -File $builder -CoreOnly
exit $LASTEXITCODE
