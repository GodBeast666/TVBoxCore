[CmdletBinding()]
param(
    [string]$BuildRoot,
    [string]$PublishDir
)

$ErrorActionPreference = 'Stop'
$builder = Join-Path $PSScriptRoot 'build_regression.ps1'

if (-not (Test-Path -LiteralPath $builder)) {
    throw "共享构建脚本不存在：$builder"
}

& $builder @PSBoundParameters
exit $LASTEXITCODE
