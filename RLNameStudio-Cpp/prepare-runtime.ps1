param(
    [Parameter(Mandatory = $true)]
    [string]$Destination
)

$ErrorActionPreference = "Stop"
$downloadUrl = "https://go.microsoft.com/fwlink/p/?LinkId=2124703"
$destinationPath = [System.IO.Path]::GetFullPath($Destination)
$destinationDirectory = Split-Path -Parent $destinationPath
$downloadPath = "$destinationPath.download"

New-Item -ItemType Directory -Path $destinationDirectory -Force | Out-Null

if (Test-Path -LiteralPath $destinationPath -PathType Leaf) {
    $cachedSignature = Get-AuthenticodeSignature -FilePath $destinationPath
    if ($cachedSignature.Status -eq "Valid" -and $cachedSignature.SignerCertificate.Subject -match "Microsoft Corporation") {
        Write-Host "Using the verified Microsoft WebView2 installer already in the build folder."
        exit 0
    }
}

Write-Host "Downloading the Microsoft WebView2 Evergreen Runtime bootstrapper..."
Invoke-WebRequest -Uri $downloadUrl -OutFile $downloadPath
$signature = Get-AuthenticodeSignature -FilePath $downloadPath
if ($signature.Status -ne "Valid" -or $signature.SignerCertificate.Subject -notmatch "Microsoft Corporation") {
    Remove-Item -LiteralPath $downloadPath -Force -ErrorAction SilentlyContinue
    throw "The downloaded WebView2 installer signature could not be verified as Microsoft-signed."
}

Move-Item -LiteralPath $downloadPath -Destination $destinationPath -Force
Write-Host "Verified WebView2 installer ready to embed."
