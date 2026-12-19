[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BinaryRoot,
    [Parameter(Mandatory)][string]$InstallerPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$BinaryRoot = (Resolve-Path -LiteralPath $BinaryRoot).Path
$InstallerPath = (Resolve-Path -LiteralPath $InstallerPath).Path
& (Join-Path $PSScriptRoot 'verify-signpath.ps1') -BinaryRoot $BinaryRoot
$thumbprint = (Get-AuthenticodeSignature -LiteralPath (Join-Path $BinaryRoot 'CheekyOpenXRLayer.dll')).SignerCertificate.Thumbprint
& (Join-Path $PSScriptRoot 'verify-signpath.ps1') -InstallerPath $InstallerPath -ExpectedThumbprint $thumbprint

$output = Join-Path $projectRoot ('build/signpath-installer-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $output | Out-Null
$setup = Join-Path $output 'CheekyCompanionSetup.exe'
Copy-Item -LiteralPath $InstallerPath -Destination $setup
if ((Get-FileHash -LiteralPath $setup).Hash -ne (Get-FileHash -LiteralPath $InstallerPath).Hash) {
    throw 'The distributable installer differs from the signed installer.'
}
if ($env:GITHUB_OUTPUT) { "directory=$output" >> $env:GITHUB_OUTPUT }
Write-Host "Verified signed installer $setup"
