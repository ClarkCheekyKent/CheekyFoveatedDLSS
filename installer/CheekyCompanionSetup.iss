; Compile with scripts/build-installer.ps1 and Inno Setup 6.3 or newer.
#ifndef AppVersion
  #error Build with scripts/build-installer.ps1 to supply the shared release version.
#endif
#ifndef SourceDir
  #define SourceDir "..\bin\Release"
#endif

[Setup]
AppId={{C12B3398-1446-49AE-B574-407638F641CA}
AppName=Cheeky Companion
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
UninstallDisplayName=Cheeky Companion
UninstallDisplayIcon={app}\CheekyCompanion.exe
OutputDir=..\bin\installer
OutputBaseFilename=CheekyCompanionSetup
SetupIconFile=..\companion\res\companion.ico
VersionInfoVersion={#AppVersion}
VersionInfoOriginalFileName=CheekyCompanionSetup.exe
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
Source: "..\openxr_layer\VK_LAYER_CHEEKY_foveated_dlss.json"; DestDir: "{app}"; Flags: ignoreversion
; Shared by the OpenXR layer, Native VR Proxy and UEVR bridge. Companion downloads
; optional NVIDIA DLLs for each user when requested.
Source: "{#SourceDir}\CheekyFoveatedDLSS\CheekyFoveatedDLSSHost.dll"; DestDir: "{app}\Host"; Flags: ignoreversion
Source: "{#SourceDir}\CheekyFoveatedDLSS\CheekyFoveatedDLSSRuntime.dll"; DestDir: "{app}\Host"; Flags: ignoreversion
; Companion installs one of these beside a game's executable on request.
Source: "{#SourceDir}\standalone-loader\dxgi.dll"; DestDir: "{app}\NativeVR"; Flags: ignoreversion
Source: "{#SourceDir}\version-loader\version.dll"; DestDir: "{app}\NativeVR"; Flags: ignoreversion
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
Source: "..\third_party\minhook\LICENSE.txt"; DestDir: "{app}"; DestName: "MinHook-LICENSE.txt"
Source: "..\third_party\imgui\LICENSE.txt"; DestDir: "{app}"; DestName: "DearImGui-LICENSE.txt"
Source: "..\third_party\openvr\LICENSE"; DestDir: "{app}"; DestName: "OpenVR-LICENSE.txt"
Source: "..\third_party\openxr\LICENSE.txt"; DestDir: "{app}"; DestName: "OpenXR-LICENSE.txt"
Source: "..\third_party\ngx-sdk\LICENSE.txt"; DestDir: "{app}"; DestName: "NVIDIA-NGX-LICENSE.txt"
Source: "..\third_party\nvof\LICENSE.txt"; DestDir: "{app}"; DestName: "NVIDIA-Optical-Flow-MIT.txt"

[Icons]
Name: "{autoprograms}\Cheeky Companion"; Filename: "{app}\CheekyCompanion.exe"

[Run]
Filename: "{app}\CheekyCompanion.exe"; Description: "Open Cheeky Companion"; Flags: postinstall nowait runasoriginaluser skipifsilent
; Cheeky Companion's own update runs this setup silently and closes itself before.
Filename: "{app}\CheekyCompanion.exe"; Flags: nowait runasoriginaluser skipifnotsilent

[Registry]
; Remove only our manifest value on uninstall, never the shared OpenXR key. An update keeps
; the layer off if the user turned it off in Cheeky Companion or an OpenXR layer tool.
Root: HKLM64; Subkey: "SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"; ValueType: dword; ValueName: "{app}\XR_APILAYER_CHEEKY_foveated_dlss.json"; ValueData: "0"; Flags: createvalueifdoesntexist uninsdeletevalue
Root: HKLM64; Subkey: "SOFTWARE\Khronos\Vulkan\ImplicitLayers"; ValueType: none; ValueName: "{app}\VK_LAYER_CHEEKY_foveated_dlss.json"; Flags: deletevalue dontcreatekey
Root: HKCU64; Subkey: "SOFTWARE\Khronos\Vulkan\LoaderSettings"; ValueType: none; ValueName: "{localappdata}\CheekyFoveatedDLSS\Vulkan\vk_loader_settings.json"; Flags: dontcreatekey uninsdeletevalue

[UninstallDelete]
Type: files; Name: "{localappdata}\CheekyFoveatedDLSS\Vulkan\vk_loader_settings.json"

[Messages]
WelcomeLabel2=Setup installs Cheeky Companion and the shared files for OpenXR, native SteamVR and LibOVR, and UEVR games.%n%nClose any games using Cheeky before installing or updating.%n%nIf Companion reports an older Native VR Proxy in Diagnostics, remove it there before installing the replacement.
FinishedLabel=Open Cheeky Companion and turn on Cheeky for your game. Use Set up for UEVR if you play with UEVR, or open Diagnostics to choose a setup for native VR.%n%nStart the game and press F8 to open Cheeky's menu.

[Code]
function HasTrackedNativeVR: Boolean;
var
  Proxies: TArrayOfString;
begin
  Result := RegGetValueNames(HKLM64, 'Software\CheekyFoveatedDLSS\NativeVR', Proxies) and (GetArrayLength(Proxies) > 0);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ExitCode: Integer;
begin
  if (CurUninstallStep = usUninstall) and HasTrackedNativeVR then begin
    if not Exec(ExpandConstant('{app}\CheekyCompanion.exe'), '--native-vr remove-all', ExpandConstant('{app}'),
        SW_HIDE, ewWaitUntilTerminated, ExitCode) or (ExitCode <> 0) then begin
      Log('Native VR Proxy removal returned ' + IntToStr(ExitCode));
      SuppressibleMsgBox('Cheeky Companion could not remove some Native VR Proxy files. Close any games using Cheeky and try uninstalling again. Check the game''s Diagnostics page if the problem continues.', mbError, MB_OK, IDOK);
      Abort;
    end;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ExitCode: Integer;
begin
  if (CurStep = ssPostInstall) and HasTrackedNativeVR then begin
    if not Exec(ExpandConstant('{app}\CheekyCompanion.exe'),
        '--native-vr refresh-all', ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, ExitCode) or (ExitCode <> 0) then begin
      Log('Native VR Proxy refresh returned ' + IntToStr(ExitCode));
      SuppressibleMsgBox('Cheeky Companion Setup could not update some Native VR Proxy loaders. Close any games using Cheeky and run Setup again. Check the game''s Diagnostics page if the problem continues.', mbError, MB_OK, IDOK);
    end;
  end;
end;
