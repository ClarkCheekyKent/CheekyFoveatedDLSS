[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [switch]$SkipTests
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$projectRoot = Split-Path -Parent $PSScriptRoot
$taskPath = $env:Path
Remove-Item Env:PATH -ErrorAction SilentlyContinue
$env:Path = $taskPath

$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path -LiteralPath $vswhere)) {
    throw "Visual Studio Installer's vswhere.exe was not found."
}

$msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\MSBuild.exe" | Select-Object -First 1
if (-not $msbuild) {
    throw "MSBuild was not found. Install the Visual Studio C++ build tools."
}

$msbuildRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $msbuild))
$vcTargetsRoot = Join-Path $msbuildRoot "Microsoft\VC"
$availableToolsets = @(
    Get-ChildItem -LiteralPath $vcTargetsRoot -Directory -Filter "v*" -ErrorAction SilentlyContinue |
        ForEach-Object {
            $platformToolsets = Join-Path $_.FullName "Platforms\x64\PlatformToolsets"
            if (Test-Path -LiteralPath $platformToolsets) {
                Get-ChildItem -LiteralPath $platformToolsets -Directory -ErrorAction SilentlyContinue |
                    Select-Object -ExpandProperty Name
            }
        } |
        Sort-Object -Unique -Descending
)
if ($availableToolsets.Count -eq 0) {
    throw "No x64 Visual C++ platform toolset was found."
}
$toolset = if ($availableToolsets -contains "v143") {
    "v143"
} else {
    $availableToolsets[0]
}

# SkipTests also avoids building test executables, including any still open
# from a local diagnostic run. Production payloads are built normally.
$buildTarget = if ($SkipTests) {
    '/t:CheekyFoveatedDLSS;CheekyOpenXRLayer;CheekyFoveatedDLSSRuntime;CheekyFoveatedDLSSUEVR;CheekyFoveatedDLSSHost;CheekyStandaloneProxy;CheekyOptiScaler;CheekyVulkanLayer;CheekyVersionProxy;CheekyCtl;CheekyCompanion'
} else { '/t:Build' }
& $msbuild `
    (Join-Path $projectRoot "CheekyFoveatedDLSS.sln") `
    /m `
    /nr:false `
    /nologo `
    /verbosity:minimal `
    $buildTarget `
    "/p:Configuration=$Configuration" `
    /p:Platform=x64 `
    "/p:PlatformToolset=$toolset"
if ($LASTEXITCODE -ne 0) {
    throw "Build failed with exit code $LASTEXITCODE."
}

if ($SkipTests) {
    Write-Host "Build completed. Test execution skipped."
    return
}

& (Join-Path $projectRoot "bin\$Configuration\CheekyNrObserverTests.exe")
if ($LASTEXITCODE -ne 0) { throw "NR native observer tests failed with exit code $LASTEXITCODE." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyNrObserverTests.exe") --opaque-vr
if ($LASTEXITCODE -ne 0) { throw "Opaque VR/native D3D12 observer tests failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyNrObserverTests.exe") --copy-metadata
if ($LASTEXITCODE -ne 0) { throw "D3D12 copy metadata regression tests failed." }
foreach ($proxy in @('reshade','streamline')) {
    & (Join-Path $projectRoot "bin\$Configuration\CheekyNrObserverTests.exe") "--wrapped-$proxy"
    if ($LASTEXITCODE -ne 0) { throw "Wrapped D3D12 observer failed: $proxy" }
}

$testExecutable = Join-Path $projectRoot "bin\$Configuration\CheekyTests.exe"
foreach ($api in @('dx11', 'dx12')) {
    foreach ($attachment in @('early', 'late')) {
        & (Join-Path $projectRoot "bin\$Configuration\CheekyStandaloneHostTests.exe") "startup-$api-$attachment"
        if ($LASTEXITCODE -ne 0) { throw "Software startup discovery failed: $api $attachment" }
    }
}
foreach ($mode in @('companion', 'layer-off', 'layer-dx11', 'layer-dx12')) {
    & (Join-Path $projectRoot "bin\$Configuration\CheekyStandaloneHostTests.exe") $mode
    if ($LASTEXITCODE -ne 0) { throw "OpenXR layer host and companion tests failed: $mode" }
}
foreach ($gazeMode in @('--manual-gaze', '--openxr-independent-on', '--openxr-independent-off')) {
    & $testExecutable $gazeMode
    if ($LASTEXITCODE -ne 0) { throw "Gaze compatibility regression failed: $gazeMode" }
}
& (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe")
if ($LASTEXITCODE -ne 0) { throw "OpenXR binding and pointer regressions failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe") --openxr-stereo-alignment
if ($LASTEXITCODE -ne 0) { throw "Direct OpenXR stereo alignment regressions failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe") --nr-native
if ($LASTEXITCODE -ne 0) { throw "Native-cadence OpenXR NR regressions failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe") --fg-gpu-validation
if ($LASTEXITCODE -ne 0) { throw "FG OpenXR image state and software GPU copy regressions failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe") --fg-shader11
if ($LASTEXITCODE -ne 0) { throw "Native D3D11 shader frame generation regressions failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe") --fg-optical-image
if ($LASTEXITCODE -ne 0) { throw "Optical image validation shader regressions failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe") --fg-auto
if ($LASTEXITCODE -ne 0) { throw "Automatic frame-generation controller regressions failed." }
foreach ($releaseCase in @('--fg-capture-release', '--fg-release-watchdog')) {
    & (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRBindingTests.exe") $releaseCase
    if ($LASTEXITCODE -ne 0) { throw "Frame-generation release gate regression failed: $releaseCase" }
}
& $testExecutable --calibration-search
if ($LASTEXITCODE -ne 0) { throw "Calibration locator scale and ambiguity regressions failed." }
& $testExecutable --libovr-policy
if ($LASTEXITCODE -ne 0) { throw "LibOVR source arbitration and calibration ownership tests failed." }
& $testExecutable --libovr-transfer
if ($LASTEXITCODE -ne 0) { throw "LibOVR D3D11/D3D12 source transfer tests failed." }
& $testExecutable --calibration-incomplete
if ($LASTEXITCODE -ne 0) { throw "Incomplete corner calibration escalation test failed." }
& $testExecutable --rr-contract
if ($LASTEXITCODE -ne 0) { throw "RR contract tests failed." }
& $testExecutable --eye-identity-gpu
if ($LASTEXITCODE -ne 0) { throw "Shadow eye identity GPU tests failed." }
& $testExecutable
if ($LASTEXITCODE -ne 0) {
    throw "Tests failed with exit code $LASTEXITCODE."
}

$uevrTest = Join-Path $projectRoot "bin\$Configuration\CheekyUEVRTests.exe"
foreach ($loaderMode in @('--loader-lifecycle', '--loader-missing', '--fg-controls')) {
    & $uevrTest $loaderMode
    if ($LASTEXITCODE -ne 0) { throw "UEVR loader regression failed: $loaderMode" }
}
& $uevrTest
if ($LASTEXITCODE -ne 0) { throw "UEVR host tests failed with exit code $LASTEXITCODE." }
& $uevrTest --conflict
if ($LASTEXITCODE -ne 0) { throw "UEVR ownership test failed with exit code $LASTEXITCODE." }
& $uevrTest --dx11
if ($LASTEXITCODE -ne 0) { throw "UEVR DX11 test failed with exit code $LASTEXITCODE." }
foreach ($mode in @("dx11", "dx11-c", "dx12", "dx12-c", "streamline", "streamline-dx11")) {
    & $uevrTest "--late-$mode"
    if ($LASTEXITCODE -ne 0) { throw "UEVR late attachment ($mode) failed with exit code $LASTEXITCODE." }
}
foreach ($mode in @("dx11", "dx11-c", "dx12", "dx12-c", "streamline", "streamline-c", "streamline-dx11")) {
    & $uevrTest "--late-$mode" --ota-runtime
    if ($LASTEXITCODE -ne 0) { throw "Graphics OTA GPU test failed: $mode" }
}
foreach ($mode in @("dx11", "dx11-c", "streamline-dx11", "dx12", "dx12-c", "streamline")) {
    & $uevrTest "--late-$mode" --inactive-afw
    if ($LASTEXITCODE -ne 0) { throw "UEVR inactive AFW ($mode) failed with exit code $LASTEXITCODE." }
}
foreach ($abi in @("022", "027", "028", "029")) {
    & $uevrTest "--openvr-late-$abi"
    if ($LASTEXITCODE -ne 0) { throw "UEVR cached OpenVR compositor ($abi) test failed." }
}
foreach ($mode in @("native", "native-c", "streamline", "missing-lower", "public-first", "public-first-c", "ota", "ota-c", "ota-streamline", "ota-ambiguous")) {
    & $uevrTest "--afw-$mode"
    if ($LASTEXITCODE -ne 0) { throw "UEVR AFW routing ($mode) failed with exit code $LASTEXITCODE." }
}

$runtimeHostTest = Join-Path $projectRoot "bin\$Configuration\CheekyRuntimeHostTests.exe"
foreach ($arguments in @(@(), @('--dx11'), @('--optiscaler'), @('--optiscaler','--dx11'), @('--conflict'), @('--transport'), @('--uevr','--transport'), @('--transport-init-failure'), @('--transport-release-drain'), @('--optiscaler','--transport'), @('--transport-forwarded'), @('--optiscaler','--transport-forwarded'))) {
    & $runtimeHostTest @arguments
    if ($LASTEXITCODE -ne 0) { throw "Generic runtime tests failed: $arguments" }
}
$standaloneHostTest = Join-Path $projectRoot "bin\$Configuration\CheekyStandaloneHostTests.exe"
foreach ($mode in @('native','native-c','streamline','missing-lower','public-first','public-first-c','ota','ota-c','ota-streamline','ota-ambiguous')) {
    & $uevrTest "--realvr-$mode"
    if ($LASTEXITCODE -ne 0) { throw "R.E.A.L. VR runtime routing failed: $mode" }
    & $standaloneHostTest "realvr-$mode" standalone
    if ($LASTEXITCODE -ne 0) { throw "R.E.A.L. VR standalone routing failed: $mode" }
}
foreach ($mode in @('libovr','libovr-legacy','libovr-late','libovr-borrowed','libovr-copied-table')) {
    & $runtimeHostTest "--$mode"
    if ($LASTEXITCODE -ne 0) { throw "Standalone LibOVR/Pimax PVR gaze failed: $mode" }
    & $runtimeHostTest --optiscaler "--$mode"
    if ($LASTEXITCODE -ne 0) { throw "OptiScaler LibOVR/Pimax PVR gaze failed: $mode" }
}
foreach ($abi in @('022','027','028','029')) {
    & $runtimeHostTest "--openvr-late-$abi"
    if ($LASTEXITCODE -ne 0) { throw "Standalone cached OpenVR compositor failed: $abi" }
    & $runtimeHostTest --optiscaler "--openvr-late-$abi"
    if ($LASTEXITCODE -ne 0) { throw "OptiScaler cached OpenVR compositor failed: $abi" }
}
foreach ($hostKind in @('standalone','optiscaler')) {
    foreach ($mode in @('dx11','dx11-c','dx12','dx12-c','streamline','streamline-dx11','fg','fg-dx11')) {
        & $standaloneHostTest $mode $hostKind
        if ($LASTEXITCODE -ne 0) { throw "Standalone host tests failed: $hostKind $mode" }
    }
}
$bootstrapTest = Join-Path $projectRoot "bin\$Configuration\CheekyBootstrapTests.exe"
foreach ($mode in @('proxy','version','version-local-dxgi','asi','missing','chain','broken-chain','loop-chain','device-chain')) {
    $proxyInput = if ($mode -like 'version*') { 'version-loader\version.dll' } else { 'standalone-loader\dxgi.dll' }
    & $bootstrapTest $mode (Join-Path $projectRoot "bin\$Configuration\$proxyInput") (Join-Path $projectRoot "bin\$Configuration\CheekyFoveatedDLSS.asi") (Join-Path $projectRoot "bin\$Configuration\CheekyBootstrapFakeHost.dll")
    if ($LASTEXITCODE -ne 0) { throw "Bootstrap tests failed: $mode" }
}
$overlayTest = Join-Path $projectRoot "bin\$Configuration\CheekyOverlayTests.exe"
& $overlayTest --shared11
if ($LASTEXITCODE -ne 0) { throw "Shared DX11 menu texture regression failed." }
& $overlayTest --ui
if ($LASTEXITCODE -ne 0) { throw "Overlay diagnostic UI tests failed." }
foreach ($api in @('dx11','dx12')) {
    foreach ($color in @('sdr','scrgb','hdr10')) {
        & $overlayTest "--$api" "--$color"
        if ($LASTEXITCODE -ne 0) { throw "Overlay tests failed: $api $color" }
    }
}
& (Join-Path $projectRoot "bin\$Configuration\CheekyRuntimeHostTests.exe") --transport-ota
if ($LASTEXITCODE -ne 0) { throw "NVIDIA OTA DX11 transport regression failed." }
& (Join-Path $projectRoot "bin\$Configuration\CheekyRuntimeHostTests.exe") --transport-ota-only
if ($LASTEXITCODE -ne 0) { throw "NVIDIA OTA-only DX11 transport regression failed." }

$coreDiscoveryTest = Join-Path $projectRoot "bin\$Configuration\CheekyCoreDiscoveryTests.exe"
foreach ($mode in @('accept','reject')) {
    & $coreDiscoveryTest $mode (Join-Path $projectRoot "bin\$Configuration\CheekyFoveatedDLSS\CheekyFoveatedDLSSRuntime.dll") (Join-Path $projectRoot "bin\$Configuration\test-fixtures\CheekyFakeCore.dll") (Join-Path $projectRoot "bin\$Configuration\test-fixtures\CheekyFakeCoreProxy.dll")
    if ($LASTEXITCODE -ne 0) { throw "NGX core discovery tests failed: $mode" }
}

foreach ($api in @('dx11','dx12','vulkan')) {
    & $coreDiscoveryTest "$api-ota" (Join-Path $projectRoot "bin\$Configuration\CheekyFoveatedDLSS\CheekyFoveatedDLSSRuntime.dll") (Join-Path $projectRoot "bin\$Configuration\test-fixtures\nvngx_dlss.dll") unused
    if ($LASTEXITCODE -ne 0) { throw "OTA runtime discovery tests failed: $api" }
}

foreach ($rrMode in @('dx12-rr', 'dx12-rr-c', 'dx12-rr-ota', 'dx12-rr-streamline', 'dx12-rr-streamline-c', 'dx12-rr-ota-streamline')) {
    & $uevrTest "--realvr-$rrMode"
    if ($LASTEXITCODE -ne 0) { throw "RR runtime test failed: $rrMode" }
    & $standaloneHostTest "realvr-$rrMode" standalone
    if ($LASTEXITCODE -ne 0) { throw "Standalone RR runtime test failed: $rrMode" }
}

& $uevrTest --lower-dx12-rr-streamline --higher-hook
if ($LASTEXITCODE -ne 0) { throw "Higher-hook Streamline RR test failed." }

Write-Host "Built and tested:"
Write-Host (Join-Path $projectRoot "bin\$Configuration\standalone-loader\dxgi.dll")
Write-Host (Join-Path $projectRoot "bin\$Configuration\version-loader\version.dll")
Write-Host (Join-Path $projectRoot "bin\$Configuration\CheekyFoveatedDLSS.asi")
Write-Host (Join-Path $projectRoot "bin\$Configuration\CheekyFoveatedDLSS\CheekyFoveatedDLSSHost.dll")
Write-Host (Join-Path $projectRoot "bin\$Configuration\CheekyUEVRBridge.dll")
Write-Host (Join-Path $projectRoot "bin\$Configuration\CheekyFoveatedDLSS\CheekyFoveatedDLSSRuntime.dll")
Write-Host (Join-Path $projectRoot "bin\$Configuration\CheekyFoveatedDLSS.addon64")
Write-Host (Join-Path $projectRoot "bin\$Configuration\CheekyOpenXRLayer.dll")
Write-Host (Join-Path $projectRoot "bin\$Configuration\XR_APILAYER_CHEEKY_foveated_dlss.json")
