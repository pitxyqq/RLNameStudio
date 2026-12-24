$ErrorActionPreference = "Stop"

$projectRoot = $PSScriptRoot
$executable = Join-Path $projectRoot "build\Release\RLNameStudio.exe"
$distributionRoot = Join-Path $projectRoot "dist"
$archivePath = Join-Path $distributionRoot "RLNameStudio-Portable.zip"

if (-not (Test-Path $executable -PathType Leaf)) {
    throw "Release executable not found: $executable"
}

New-Item -ItemType Directory -Path $distributionRoot -Force | Out-Null

if (Test-Path $archivePath -PathType Leaf) {
    Remove-Item -LiteralPath $archivePath -Force
}
Compress-Archive -Path $executable,(Join-Path $projectRoot "PORTABLE-README.txt") `
    -DestinationPath $archivePath -CompressionLevel Optimal

# Same format as sha256sum, so either tool can check the download.
$hash = (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText("$archivePath.sha256", "$hash  $(Split-Path -Leaf $archivePath)`n")

Write-Host "SHA-256: $hash"
Write-Host "Optional portable ZIP ready: $archivePath"
