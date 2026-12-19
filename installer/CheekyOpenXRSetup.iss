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
; Cheeky Companion's own update runs this setup silently and closes itself before.
Filename: "{app}\CheekyCompanion.exe"; Flags: nowait runasoriginaluser skipifnotsilent

[Registry]
; Remove only our manifest value on uninstall, never the shared OpenXR key. An update keeps
; the layer off if the user turned it off in Cheeky Companion or an OpenXR layer tool.
Root: HKLM64; Subkey: "SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"; ValueType: dword; ValueName: "{app}\XR_APILAYER_CHEEKY_foveated_dlss.json"; ValueData: "0"; Flags: createvalueifdoesntexist uninsdeletevalue

[Messages]
WelcomeLabel2=This installs shared OpenXR support for Cheeky Foveated DLSS: DLSS frame generation, automatic stereo alignment, eye calibration and eye tracking.%n%nClose all games using Cheeky before installing or updating.%n%nThen turn your games on in Cheeky Companion, which this adds to the Start menu. For games you play with UEVR, press Set up for UEVR there. Games without an OpenXR or UEVR startup path use a per-game Cheeky Standalone loader.
FinishedLabel=Cheeky OpenXR support is installed.%n%nOpen Cheeky Companion from the Start menu to enable Cheeky for your game. If the game is already running, restart it to load Cheeky. Press F8 in a standalone OpenXR game to open the Cheeky menu.

[Code]
procedure SavePreviousPayload(const Folder, FileName: String);
var
  Source, Target: String;
begin
  Source := ExpandConstant('{app}\') + Folder + '\' + FileName;
  Target := ExpandConstant('{tmp}\PreviousNativeVR\') + Folder + '\' + FileName;
  if FileExists(Source) and ForceDirectories(ExtractFileDir(Target)) then
    if not FileCopy(Source, Target, False) then
      Log('Could not save previous Native VR payload file ' + Source);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ExitCode: Integer;
  Proxies: TArrayOfString;
begin
  if (CurUninstallStep = usUninstall) and RegGetValueNames(HKLM64, 'Software\CheekyFoveatedDLSS\NativeVR', Proxies) and (GetArrayLength(Proxies) > 0) then begin
    if not Exec(ExpandConstant('{app}\CheekyCompanion.exe'), '--native-vr remove-all', ExpandConstant('{app}'),
        SW_HIDE, ewWaitUntilTerminated, ExitCode) or (ExitCode <> 0) then begin
      Log('Native VR Proxy removal returned ' + IntToStr(ExitCode));
      SuppressibleMsgBox('Uninstall could not remove some Native VR Proxy files. Close any games using Cheeky and try again. Check the game''s Diagnostics page if the problem continues.', mbError, MB_OK, IDOK);
      Abort;
    end;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ExitCode: Integer;
begin
  if CurStep = ssInstall then begin
    SavePreviousPayload('NativeVR', 'dxgi.dll');
    SavePreviousPayload('NativeVR', 'version.dll');
    SavePreviousPayload('Host', 'CheekyFoveatedDLSSHost.dll');
    SavePreviousPayload('Host', 'CheekyFoveatedDLSSRuntime.dll');
  end;
  if CurStep = ssPostInstall then begin
    if not Exec(ExpandConstant('{app}\CheekyCompanion.exe'),
        '--native-vr refresh-all "' + ExpandConstant('{tmp}\PreviousNativeVR') + '"', ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, ExitCode) or (ExitCode <> 0) then begin
      Log('Native VR Proxy refresh returned ' + IntToStr(ExitCode));
      SuppressibleMsgBox('Setup could not update some Native VR Proxy files. Close any games using Cheeky and run Setup again. Check the game''s Diagnostics page if the problem continues.', mbError, MB_OK, IDOK);
    end;
  end;
end;
