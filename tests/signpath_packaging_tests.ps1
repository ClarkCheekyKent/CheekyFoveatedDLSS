[CmdletBinding()]
param()
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$fixture = Join-Path $projectRoot ('build/signpath-test-' + [guid]::NewGuid().ToString('N'))
$binaries = Join-Path $fixture 'binaries'
$installer = Join-Path $fixture 'installer/CheekyCompanionSetup.exe'
New-Item -ItemType Directory -Path (Split-Path -Parent $installer) -Force | Out-Null
Set-Content -LiteralPath $installer -Value 'synthetic signed installer fixture' -Encoding ascii
$relativePaths = @(
    'CheekyUEVRBridge.dll',
    'CheekyOpenXRLayer.dll', 'CheekyCompanion.exe',
    'CheekyFoveatedDLSS/CheekyFoveatedDLSSHost.dll',
    'CheekyFoveatedDLSS/CheekyFoveatedDLSSRuntime.dll',
    'standalone-loader/dxgi.dll', 'version-loader/version.dll'
)
foreach ($relative in $relativePaths) {
    $path = Join-Path $binaries $relative
    New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
    Set-Content -LiteralPath $path -Value "synthetic signed binary: $relative" -Encoding ascii
}
function Assert-Rejected($Action, [string]$Message) {
    $rejected = $false
    try { & $Action } catch {
        if ($_.Exception.Message -notlike "*$Message*") { throw }
        $rejected = $true
    }
    if (-not $rejected) { throw "Expected rejection: $Message" }
}
# Exercise the real Windows check before introducing the certificate stub.
Assert-Rejected { & "$projectRoot/scripts/verify-signpath.ps1" -InstallerPath $installer } 'Signature check failed'

# Mock certificate responses while exercising the actual release copy and verification.
$signatureFixture = @{ Status = 'NotTrusted'; Message = 'Synthetic test result'; InstallerThumbprint = 'TEST-CERT'; InstallerPath = $installer }
Set-Item Function:Get-AuthenticodeSignature -Value ({
    param([string]$LiteralPath)
    [pscustomobject]@{
        Status = $signatureFixture.Status
        StatusMessage = $signatureFixture.Message
        SignerCertificate = [pscustomobject]@{
            Thumbprint = $(if ($LiteralPath -eq $signatureFixture.InstallerPath) { $signatureFixture.InstallerThumbprint } else { 'TEST-CERT' })
        }
    }
}.GetNewClosure())
$signatureFixture.Status = 'HashMismatch'
Assert-Rejected { & "$projectRoot/scripts/package-signpath.ps1" -BinaryRoot $binaries -InstallerPath $installer } 'Signature check failed'
$signatureFixture.Status = 'UnknownError'
Assert-Rejected { & "$projectRoot/scripts/verify-signpath.ps1" -InstallerPath $installer } 'Signature check failed'
# Authenticode reports the sentence without the HRESULT suffix or final period.
$signatureFixture.Message = ([Runtime.InteropServices.Marshal]::GetExceptionForHR(-2146762487).Message -replace '\s*\((Exception from HRESULT: )?0x800B0109\)$', '').Trim().TrimEnd('.')
& "$projectRoot/scripts/verify-signpath.ps1" -InstallerPath $installer
$signatureFixture.Message = 'Synthetic test result'
$signatureFixture.Status = 'NotTrusted'
$signatureFixture.InstallerThumbprint = 'OTHER-CERT'
Assert-Rejected { & "$projectRoot/scripts/package-signpath.ps1" -BinaryRoot $binaries -InstallerPath $installer } 'Unexpected signing certificate'
$signatureFixture.InstallerThumbprint = 'TEST-CERT'
$held = Join-Path $binaries 'version-loader/version.dll'
Move-Item -LiteralPath $held -Destination "$held.missing"
Assert-Rejected { & "$projectRoot/scripts/package-signpath.ps1" -BinaryRoot $binaries -InstallerPath $installer } 'Missing signed file'
Move-Item -LiteralPath "$held.missing" -Destination $held

$previousOutput = $env:GITHUB_OUTPUT
try {
    $env:GITHUB_OUTPUT = Join-Path $fixture 'outputs.txt'
    & "$projectRoot/scripts/package-signpath.ps1" -BinaryRoot $binaries -InstallerPath $installer
    $output = ((Get-Content -LiteralPath $env:GITHUB_OUTPUT | Where-Object { $_ -like 'directory=*' }) -replace '^directory=', '')
} finally { $env:GITHUB_OUTPUT = $previousOutput }
$files = @(Get-ChildItem -LiteralPath $output -Force)
if ($files.Count -ne 1 -or $files[0].PSIsContainer -or $files[0].Name -cne 'CheekyCompanionSetup.exe') {
    throw 'Expected one distributable Companion installer.'
}
if ((Get-FileHash -LiteralPath $files[0].FullName).Hash -ne (Get-FileHash -LiteralPath $installer).Hash) {
    throw 'The distributable installer differs from the signed input.'
}
Write-Host 'PASS: signature rejection, certificate mismatch, missing input and a single verified Companion installer.'
