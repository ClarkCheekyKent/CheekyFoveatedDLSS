; Compile with scripts/build-installer.ps1 and Inno Setup 6.3 or newer.
#ifndef AppVersion
  #error Build with scripts/build-installer.ps1 to supply the shared release version.
#endif
#ifndef SourceDir
  #define SourceDir "..\bin\Release"
#endif

[Setup]
AppId={{C12B3398-1446-49AE-B574-407638F641CA}
AppName=Cheeky OpenXR Support
AppVersion={#AppVersion}
AppPublisher=Cheeky Foveated DLSS
DefaultDirName={commonpf}\CheekyFoveatedDLSS\OpenXR
DisableDirPage=yes
DisableWelcomePage=no
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
UninstallDisplayName=Cheeky OpenXR Support
OutputDir=..\bin\installer
OutputBaseFilename=CheekyOpenXRSetup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
LicenseFile=..\LICENSE
CloseApplications=yes
RestartApplications=no
; Asks Explorer to refresh its icons, as it can keep showing those of the replaced version.
ChangesAssociations=yes
; Keep the original identity, install path and mutex for upgrades from the old name.
SetupMutex=CheekyOpenXREyeTrackingSetup

[Files]
Source: "{#SourceDir}\CheekyOpenXRLayer.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\XR_APILAYER_CHEEKY_foveated_dlss.json"; DestDir: "{app}"; Flags: ignoreversion
; Used only by games turned on in Cheeky Companion or cheeky-openxr-game.ps1. Cheeky
; Companion downloads nvngx_dlssnr.dll and nvngx_dlssg.dll for each user; setup never installs or removes them.
Source: "{#SourceDir}\CheekyFoveatedDLSS\CheekyFoveatedDLSSHost.dll"; DestDir: "{app}\Host"; Flags: ignoreversion
Source: "{#SourceDir}\CheekyFoveatedDLSS\CheekyFoveatedDLSSRuntime.dll"; DestDir: "{app}\Host"; Flags: ignoreversion
; Cheeky Companion copies these two to UEVR's own folder when the user asks for it.
Source: "{#SourceDir}\CheekyUEVRBridge.dll"; DestDir: "{app}\UEVR"; Flags: ignoreversion
Source: "..\uevr\scripts\cheeky_foveated_dlss.lua"; DestDir: "{app}\UEVR"; Flags: ignoreversion
Source: "..\scripts\cheeky-openxr-game.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\CheekyCompanion.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\companion\THIRD-PARTY.txt"; DestDir: "{app}"; DestName: "Companion-THIRD-PARTY.txt"
Source: "..\companion\ui\Sim-QVFR-LICENSE.md"; DestDir: "{app}"
Source: "..\companion\fonts\alfaslabone\OFL.txt"; DestDir: "{app}"; DestName: "AlfaSlabOne-LICENSE.txt"
Source: "..\companion\fonts\dmsans\OFL.txt"; DestDir: "{app}"; DestName: "DMSans-LICENSE.txt"
Source: "..\companion\fonts\jost\OFL.txt"; DestDir: "{app}"; DestName: "Jost-LICENSE.txt"
Source: "..\LICENSE"; DestDir: "{app}"
Source: "..\third_party\reshade\deps\minhook\LICENSE.txt"; DestDir: "{app}"; DestName: "MinHook-LICENSE.txt"
Source: "..\third_party\reshade\deps\imgui\LICENSE.txt"; DestDir: "{app}"; DestName: "DearImGui-LICENSE.txt"
Source: "..\third_party\openvr\LICENSE"; DestDir: "{app}"; DestName: "OpenVR-LICENSE.txt"
Source: "..\third_party\openxr\LICENSE.txt"; DestDir: "{app}"; DestName: "OpenXR-LICENSE.txt"
Source: "..\third_party\ngx-sdk\LICENSE.txt"; DestDir: "{app}"; DestName: "NVIDIA-NGX-LICENSE.txt"
Source: "..\third_party\nvof\LICENSE.txt"; DestDir: "{app}"; DestName: "NVIDIA-Optical-Flow-MIT.txt"

[Icons]
Name: "{autoprograms}\Cheeky Companion"; Filename: "{app}\CheekyCompanion.exe"

[Run]
; Cheeky Companion's own update runs this setup silently and closes itself before.
Filename: "{app}\CheekyCompanion.exe"; Flags: nowait runasoriginaluser skipifnotsilent

[Registry]
; Remove only our manifest value on uninstall, never the shared OpenXR key. An update keeps
; the layer off if the user turned it off in Cheeky Companion or an OpenXR layer tool.
Root: HKLM64; Subkey: "SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"; ValueType: dword; ValueName: "{app}\XR_APILAYER_CHEEKY_foveated_dlss.json"; ValueData: "0"; Flags: createvalueifdoesntexist uninsdeletevalue

[Messages]
WelcomeLabel2=This installs shared OpenXR support for Cheeky Foveated DLSS: DLSS frame generation, automatic stereo alignment, eye calibration and eye tracking.%n%nClose your OpenXR games before installing or updating.%n%nThen turn your games on in Cheeky Companion, which this adds to the Start menu. For games you play with UEVR, press Set up for UEVR there. The Cheeky standalone loader and ReShade add-on are installed separately for each game.
FinishedLabel=Cheeky OpenXR support has been installed.%n%nStart or restart your game with its Cheeky loader, or turn it on in Cheeky Companion from the Start menu. In standalone, press F8 to configure experimental frame generation on compatible NVIDIA hardware.%n%nFor Zero Caliber 2 on Pimax OpenXR, the experimental quad publication toggle is under Headset > Quad views. Restart the game after changing it and choose 2x Optiflow to test frame generation.%n%nEye tracking requires a compatible headset and OpenXR runtime. This installation is shared by your OpenXR games.
