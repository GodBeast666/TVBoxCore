param(
    [string]$Xiugou = "$PSScriptRoot\..\..\XiugouTV",
    [string]$MisaData = "$PSScriptRoot\..\..\MisaTV-main\build\windows\x64\runner\Release\userdata",
    [string]$NativeBin = "$PSScriptRoot\..\build\oneclick-release\bin",
    [string]$MisaPortable,
    [string]$MisaSource,
    [switch]$XiugouOnly
)

$ErrorActionPreference = 'Stop'
$target = Join-Path (Resolve-Path "$PSScriptRoot\..") 'analyzer-runtime'

function Copy-RuntimeTree($Source, $Destination) {
    if (!(Test-Path -LiteralPath $Source -PathType Container)) { throw "Missing runtime: $Source" }
    New-Item -ItemType Directory -Path $Destination -Force | Out-Null
    & robocopy.exe $Source $Destination /E /XJ /R:1 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "Runtime copy failed ($LASTEXITCODE): $Source" }
}

if ($MisaPortable) {
    $package = (Resolve-Path -LiteralPath $MisaPortable).Path
    $assets = Join-Path $package 'data\flutter_assets\assets\jvm'
    $destination = Join-Path $target 'misatv\jvm\portable'
    $required = @('runtime\jre\bin\java.exe', 'runtime\d2j\dex-tools-v2.4.jar',
                  'runtime\libs\okhttp-3.14.9.jar', 'data\flutter_assets\assets\jvm\spider-host.jar')
    foreach ($relative in $required) {
        if (!(Test-Path -LiteralPath (Join-Path $package $relative) -PathType Leaf)) {
            throw "Missing portable MisaTV component: $relative"
        }
    }
    if (Test-Path -LiteralPath $destination) { throw "Destination already exists: $destination" }
    foreach ($component in @('jre', 'd2j', 'libs')) {
        Copy-RuntimeTree (Join-Path $package "runtime\$component") (Join-Path $destination $component)
    }
    $shims = New-Item -ItemType Directory -Path (Join-Path $destination 'shims')
    Get-ChildItem -LiteralPath $assets -File -Filter '*.jar' | Copy-Item -Destination $shims.FullName
    $notices = Join-Path $package 'data\flutter_assets\NOTICES.Z'
    if (Test-Path -LiteralPath $notices -PathType Leaf) {
        Copy-Item -LiteralPath $notices -Destination $destination
    }
    if ($MisaSource) {
        foreach ($name in @('LICENSE', 'THIRD-PARTY-NOTICES.md')) {
            Copy-Item -LiteralPath (Join-Path $MisaSource $name) -Destination $destination
        }
    }
    Get-ChildItem -LiteralPath $destination -File -Recurse | Sort-Object FullName | ForEach-Object {
        $relative = $_.FullName.Substring($destination.Length + 1).Replace('\', '/')
        "$((Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant())  $relative"
    } | Set-Content -LiteralPath (Join-Path $destination 'components.sha256') -Encoding ascii
    Write-Host "Analyzer MisaTV JVM: $destination"
    exit 0
}

Copy-RuntimeTree "$Xiugou\runtime\jre" "$target\xiugou\jre"
Copy-RuntimeTree "$Xiugou\companion\dist" "$target\xiugou\dist"
Copy-RuntimeTree "$Xiugou\licenses" "$target\xiugou\licenses"
if (Test-Path -LiteralPath "$Xiugou\LICENSE") {
    Copy-Item -LiteralPath "$Xiugou\LICENSE" -Destination "$target\xiugou\LICENSE" -Force
}
if ($XiugouOnly) {
    Write-Host "Analyzer XiugouTV Companion: $target\xiugou"
    exit 0
}

$companions = "$PSScriptRoot\..\build\source-analysis\jvm-companions"
if (Test-Path -LiteralPath $companions) {
    Copy-RuntimeTree $companions "$target\jvm-companions"
}

$misa = Get-ChildItem -LiteralPath "$MisaData\jvm" -Directory |
    Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'shims/spider-host.jar') } |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($misa) {
    Copy-RuntimeTree $misa.FullName "$target\misatv\jvm\$($misa.Name)"
    $misaNotices = "$PSScriptRoot\..\..\MisaTV-main\THIRD-PARTY-NOTICES.md"
    if (Test-Path -LiteralPath $misaNotices) {
        Copy-Item -LiteralPath $misaNotices -Destination "$target\misatv" -Force
    }
    $jarDirectory = "$MisaData\jvm_cache\jars"
    $payloadDirectory = "$MisaData\jvm_cache\payloads"
    $rawTarget = "$target\misatv\jvm_cache\jars"
    if (Test-Path -LiteralPath $payloadDirectory) {
        Copy-RuntimeTree $payloadDirectory "$target\misatv\jvm_cache\payloads"
        New-Item -ItemType Directory -Path $rawTarget -Force | Out-Null
        foreach ($payload in Get-ChildItem -LiteralPath $payloadDirectory -Directory) {
            $raw = Join-Path $jarDirectory "$($payload.Name).jar"
            if (Test-Path -LiteralPath $raw -PathType Leaf) {
                Copy-Item -LiteralPath $raw -Destination $rawTarget -Force
            }
        }
    }
}

New-Item -ItemType Directory -Path "$target\native" -Force | Out-Null
foreach ($file in @('TVBoxCore.dll', 'tvbox_dex_inventory.exe')) {
    Copy-Item -LiteralPath (Join-Path $NativeBin $file) -Destination "$target\native" -Force
}

'xiugou/dist/companion-service.jar', 'xiugou/jre/bin/java.exe', 'xiugou/dist/pyruntime/python.exe',
'xiugou/dist/noderuntime/node.exe', 'xiugou/dist/phpruntime/php.exe', 'native/TVBoxCore.dll' |
    ForEach-Object {
        $hash = Get-FileHash -LiteralPath (Join-Path $target $_) -Algorithm SHA256
        "$($hash.Hash.ToLowerInvariant())  $_"
    } | Set-Content -LiteralPath "$target\components.sha256" -Encoding ascii
Write-Host "Analyzer runtime: $target"
exit 0
