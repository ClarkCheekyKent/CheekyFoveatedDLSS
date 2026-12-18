[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release")][string]$Configuration = "Release",
    [ValidateSet("Standalone")][string]$Mode = "Standalone",
    [ValidatePattern('^[A-Za-z0-9][A-Za-z0-9.-]*$')][string]$Label = "build",
    [string]$BinaryRoot = "",
    [string]$OpenXRSetupPath,
    [switch]$IncludeOpenXRSetup = $true,
    [switch]$IncludeVulkan = $true,
    [switch]$VulkanFixedSrTest
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
$projectRoot = Split-Path -Parent $PSScriptRoot
if (-not $BinaryRoot) { $BinaryRoot = Join-Path $projectRoot "bin\$Configuration" }
$BinaryRoot = [IO.Path]::GetFullPath($BinaryRoot)
if (-not $OpenXRSetupPath) { $OpenXRSetupPath = Join-Path $projectRoot "bin\installer\CheekyOpenXRSetup.exe" }
$versionText = Get-Content -LiteralPath (Join-Path $projectRoot "shared\version.h") -Raw
if ($versionText -notmatch '#define CHEEKY_VERSION "([0-9.]+)"') { throw "Version not found." }
$version = $Matches[1]
Add-Type -AssemblyName System.IO.Compression.FileSystem

$files = [ordered]@{
    "README.md" = Join-Path $projectRoot "standalone\README.md"
    "dxgi.dll" = Join-Path $BinaryRoot "standalone-loader\dxgi.dll"
    "version.dll" = Join-Path $BinaryRoot "version-loader\version.dll"
}
foreach ($dll in @("CheekyFoveatedDLSSHost.dll", "CheekyFoveatedDLSSRuntime.dll")) {
    $files["CheekyFoveatedDLSS\" + $dll] = Join-Path $BinaryRoot ("CheekyFoveatedDLSS\" + $dll)
}
$files["licenses\Cheeky-GPLv3.txt"] = Join-Path $projectRoot "LICENSE"
$files["licenses\MinHook.txt"] = Join-Path $projectRoot "third_party\minhook\LICENSE.txt"
$files["licenses\OpenVR.txt"] = Join-Path $projectRoot "third_party\openvr\LICENSE"
$files["licenses\DearImGui.txt"] = Join-Path $projectRoot "third_party\imgui\LICENSE.txt"
$files["licenses\Sim-QVFR.md"] = Join-Path $projectRoot "companion\ui\Sim-QVFR-LICENSE.md"
$files["licenses\AlfaSlabOne.txt"] = Join-Path $projectRoot "companion\fonts\alfaslabone\OFL.txt"
$files["licenses\DMSans.txt"] = Join-Path $projectRoot "companion\fonts\dmsans\OFL.txt"
$files["licenses\Jost.txt"] = Join-Path $projectRoot "companion\fonts\jost\OFL.txt"
$files["licenses\NVIDIA-Optical-Flow-MIT.txt"] = Join-Path $projectRoot "third_party\nvof\LICENSE.txt"
if ($IncludeVulkan -or $VulkanFixedSrTest) {
    $files["CheekyVulkanLayer.dll"] = Join-Path $BinaryRoot "CheekyVulkanLayer.dll"
    $files["CheekyFoveatedDLSS\Vulkan\Cheeky.json"] = Join-Path $projectRoot "vulkan_layer\Cheeky.json"
    $files["licenses\Vulkan-Headers.txt"] = Join-Path $projectRoot "third_party\vulkan\LICENSE.txt"
}
if ($VulkanFixedSrTest) {
    $files["CheekyFoveatedDLSS\CheekyFoveatedDLSS.ini"] = Join-Path $projectRoot "vulkan_layer\Fixed-SR.ini"
    $files["Vulkan-Test-README.txt"] = Join-Path $projectRoot "vulkan_layer\TEST-README.txt"
}
if ($IncludeOpenXRSetup) {
    $files["OpenXR\CheekyOpenXRSetup.exe"] = $OpenXRSetupPath
}
foreach ($fileSource in $files.Values) {
    if (-not (Test-Path -LiteralPath $fileSource -PathType Leaf)) { throw "Missing input: $fileSource. Build first." }
}

$stage = Join-Path $projectRoot ("build\standalone-package-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $stage | Out-Null
foreach ($entry in $files.GetEnumerator()) {
    $destination = Join-Path $stage $entry.Key
    New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force | Out-Null
    Copy-Item -LiteralPath $entry.Value -Destination $destination
}
$archive = Join-Path $BinaryRoot "CheekyFoveatedDLSS-$version-$Mode-$Label.zip"
# CreateFromDirectory has no overwrite flag; remove the previous archive.
if (Test-Path -LiteralPath $archive) { Remove-Item -LiteralPath $archive -Force }
[IO.Compression.ZipFile]::CreateFromDirectory($stage, $archive)

$zip = [IO.Compression.ZipFile]::OpenRead($archive)
try {
    $expected = @($files.Keys | ForEach-Object { $_.Replace('\', '/') })
    $payload = @($zip.Entries | Where-Object { -not $_.FullName.EndsWith('/') })
    if ($payload.Count -ne $expected.Count) { throw "Unexpected ZIP payload count." }
    foreach ($entry in $payload) {
        $name = $entry.FullName.Replace('\', '/')
        if ($expected -notcontains $name) { throw "Unexpected ZIP entry: $name" }
        $stream = $entry.Open()
        $sha = [Security.Cryptography.SHA256]::Create()
        try { $hash = [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '').ToLowerInvariant() }
        finally { $sha.Dispose(); $stream.Dispose() }
        $localHash = (Get-FileHash -LiteralPath (Join-Path $stage $name) -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($hash -ne $localHash) { throw "ZIP checksum mismatch: $name" }
    }
} finally { $zip.Dispose() }
Write-Host "Packaged and verified: $archive"
Get-FileHash -LiteralPath $archive -Algorithm SHA256
