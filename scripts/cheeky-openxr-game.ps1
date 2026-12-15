# Turns Cheeky on or off for one OpenXR game, for the current user.
# The game needs no Cheeky files in its own folder. Restart it after a change.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[^\\/:*?"<>|]+\.exe$')][string]$Exe,
    [switch]$Disable
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$key = 'HKCU:\Software\CheekyFoveatedDLSS\OpenXR\Games'
$name = $Exe.ToLowerInvariant()

if ($Disable) {
    if ((Test-Path -LiteralPath $key) -and ((Get-Item -LiteralPath $key).GetValueNames() -contains $name)) {
        Remove-ItemProperty -LiteralPath $key -Name $name
    }
    Write-Host "Cheeky will no longer start through OpenXR in $name."
} else {
    if (-not (Test-Path -LiteralPath $key)) { New-Item -Path $key -Force | Out-Null }
    New-ItemProperty -LiteralPath $key -Name $name -Value 1 -PropertyType DWord -Force | Out-Null
    Write-Host "Cheeky will start through OpenXR in $name."
    Write-Host 'Do not also use a Cheeky loader, ReShade add-on or UEVR plugin in this game.'
}
