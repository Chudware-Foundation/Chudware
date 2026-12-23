; packaging/windows/chudware.iss — Inno Setup installs the finalized source-free payload
; byte-for-byte and invokes the signed native manifest-owned uninstaller before Inno removes
; bookkeeping. The helper binds to the registered root and deletes verified handles only.
;
; Build (on a Windows host with Inno Setup 6 installed):
;   python -m services.installer.build_release --out dist
; The Python command stages the payload, reads CHUDWARE_VERSION from the generated header,
; invokes ISCC with /DAppVersion, and applies the optional signing hook.
;
; See docs/reference/PACKAGING_WINDOWS.md for the full walkthrough.

#ifndef PayloadDir
  #define PayloadDir "..\..\dist\Chudware"
#endif
#ifndef AppVersion
  #error AppVersion must be supplied by services.installer.build_release from chudware_version.h
#endif
#ifndef InstallerOutputDir
  #define InstallerOutputDir "..\..\dist"
#endif
#ifndef UninstallHelperSha256
  #error UninstallHelperSha256 must come from the finalized signed payload manifest
#endif

; --- learned mesh-advisor runtime ---------------------------------------------------------
; libchudware.dll resolves its ONNX advisor model package relative to its own module, which
; is {app} in this flat layout, so the package installs as {app}\polymesh-advisor beside the
; engine and the ONNX Runtime installs beside both.
;
; The payload carries either the whole closure or none of it. A partial closure is a
; permanently dead optimizer that silently falls back on every study, so ISCC refuses to
; build an installer around one; a payload from a build with the advisor disabled carries
; neither the runtime nor the package and installs exactly as it did before.
#define AdvisorPackage "polymesh-advisor"
; ISPP's FileExists resolves a relative name against ISCC's working directory while a Source
; entry resolves it against this script's directory. Probe through an explicitly rooted copy
; of PayloadDir so the gate below can never decide "no advisor" from the wrong directory.
#if Pos(":", PayloadDir) == 2
  #define AdvisorProbeDir PayloadDir
#else
  #define AdvisorProbeDir AddBackslash(SourcePath) + PayloadDir
#endif
#define AdvisorProbePackage AdvisorProbeDir + "\" + AdvisorPackage
#if FileExists(AdvisorProbeDir + "\onnxruntime.dll") || DirExists(AdvisorProbePackage)
  #define AdvisorPayload
  #if !FileExists(AdvisorProbeDir + "\onnxruntime.dll")
    #error Staged payload has a polymesh-advisor package but no onnxruntime.dll; the advisor cannot load. Rebuild the engine so its ONNX Runtime is staged, then restage the payload.
  #endif
  #if !FileExists(AdvisorProbePackage + "\model.onnx")
    #error Staged advisor package is missing model.onnx; refusing to ship an installer whose mesh optimizer is dead.
  #endif
  #if !FileExists(AdvisorProbePackage + "\normalization.json")
    #error Staged advisor package is missing normalization.json; refusing to ship an installer whose mesh optimizer is dead.
  #endif
  #if !FileExists(AdvisorProbePackage + "\clamps.json")
    #error Staged advisor package is missing clamps.json; refusing to ship an installer whose mesh optimizer is dead.
  #endif
  #if !FileExists(AdvisorProbePackage + "\ood.json")
    #error Staged advisor package is missing ood.json; refusing to ship an installer whose mesh optimizer is dead.
  #endif
  ; Excluded from the recursive row below because the explicit rows own them, exactly like
  ; the compiled sidecars: one row per artifact, so ISCC fails closed on a missing one.
  #define AdvisorExcludes ",onnxruntime.dll," + AdvisorPackage + "," + AdvisorPackage + "\*"
#else
  #define AdvisorExcludes ""
#endif

; Version resources take four numbers, without a prerelease suffix.
#if Pos("-", AppVersion) > 0
  #define NumericVersion Copy(AppVersion, 1, Pos("-", AppVersion) - 1) + ".0"
#else
  #define NumericVersion AppVersion + ".0"
#endif

[Setup]
AppId={{6B9E2E6B-6B7B-4B7B-9B7B-AICADSETUP01}
AppName=Chudware
AppVersion={#AppVersion}
AppPublisher=Chudware contributors
AppPublisherURL=https://chudware.com
AppSupportURL=https://github.com/Chudware-Foundation/Chudware/issues
AppUpdatesURL=https://github.com/Chudware-Foundation/Chudware/releases
AppContact=support@chudware.com
AppComments=Parametric CAD with simulation, CAM and an AI copilot
AppCopyright=Copyright (c) 2026 Hunter Edmonds and Chudware contributors
; The per-user location is deliberate: it avoids elevation/profile substitution and is the
; canonical root recorded in HKCU Programs-and-Features. The native uninstall helper requires
; this exact registered identity before it opens any manifest-owned child.
PrivilegesRequired=lowest
DefaultDirName={localappdata}\Programs\Chudware
DefaultGroupName=Chudware
DisableProgramGroupPage=yes
OutputDir={#InstallerOutputDir}
OutputBaseFilename=Chudware-Setup-{#AppVersion}-x86_64
Compression=lzma2/max
SolidCompression=yes
; One LZMA2 stream compressed the ~2 GB payload on a single core for over seven minutes.
; 128 MB blocks compress on 8 threads in a separate 64-bit process (about 3 GB of
; memory) while ISCC keeps reading files: about 7x faster, and Setup.exe about 0.2% bigger.
; Setup still decompresses one stream, at the same speed.
LZMAUseSeparateProcess=yes
LZMANumBlockThreads=8
LZMABlockSize=131072
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
VersionInfoVersion={#NumericVersion}
VersionInfoProductVersion={#NumericVersion}
VersionInfoProductTextVersion={#NumericVersion}
VersionInfoTextVersion={#NumericVersion}
VersionInfoProductName=Chudware
VersionInfoCompany=Chudware contributors
VersionInfoDescription=Chudware Setup
VersionInfoCopyright=Copyright (c) 2026 Hunter Edmonds and Chudware contributors
LicenseFile=..\..\LICENSE
; Shown before installation starts, with the update-check choice on the next page.
InfoBeforeFile=privacy.txt
; Never replayed on an upgrade: the app's own setting is newer.
UsePreviousTasks=no
WizardStyle=modern
DisableWelcomePage=no
; Branding: the setup program's own icon, the Installed Apps entry, and the wizard art at
; 100% and 200% scale (assets/make_logo.py).
SetupIconFile=..\..\assets\app.ico
UninstallDisplayName=Chudware
UninstallDisplayIcon={app}\chudware.exe
WizardImageFile=branding\wizard.bmp,branding\wizard-2x.bmp
WizardSmallImageFile=branding\wizard-small.bmp,branding\wizard-small-2x.bmp
; Refresh Explorer once the [Registry] file types are written.
ChangesAssociations=yes
; Ask Windows Restart Manager to close apps holding files under {app} before uninstall.
; Release staging rejects PDBs/source, and the protected sidecars below are explicit so ISCC
; fails closed if any compiled output is missing.
CloseApplications=yes
RestartApplications=no

[Files]
; Production installation is a byte-for-byte copy of the already verified, source-free payload.
; Developer Python provisioning remains available through services/installer/install.ps1 but is
; never executed by the packaged installer. Explicit protected rows make ISCC fail closed when a
; compiled sidecar or signed manifest is absent.
Source: "{#PayloadDir}\*"; DestDir: "{app}"; \
    Excludes: "chudware-worker.exe,chudware-mcp.exe,chudware-uninstall-helper.exe,payload-manifest.v1.json,payload-manifest.v1.sig,install.ps1{#AdvisorExcludes}"; \
    Flags: recursesubdirs createallsubdirs ignoreversion
; packaging/windows/build_sidecars.ps1 creates these before the manifest is hashed. The rest of
; their sidecars folder comes with the recursive row.
Source: "{#PayloadDir}\sidecars\chudware-worker.exe"; DestDir: "{app}\sidecars"; Flags: ignoreversion
Source: "{#PayloadDir}\sidecars\chudware-mcp.exe"; DestDir: "{app}\sidecars"; Flags: ignoreversion
Source: "{#PayloadDir}\chudware-uninstall-helper.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\payload-manifest.v1.json"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\payload-manifest.v1.sig"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\install.ps1"; DestDir: "{app}"; Flags: ignoreversion
#ifdef AdvisorPayload
; Learned mesh-advisor closure: the ONNX Runtime the engine imports plus the exact four
; artifacts pm::advisor::Advisor opens. Nothing else from the model's bench directory is
; packaged — the cross-validation dumps and dashboard there are campaign evidence.
Source: "{#PayloadDir}\onnxruntime.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\{#AdvisorPackage}\model.onnx"; DestDir: "{app}\{#AdvisorPackage}"; Flags: ignoreversion
Source: "{#PayloadDir}\{#AdvisorPackage}\normalization.json"; DestDir: "{app}\{#AdvisorPackage}"; Flags: ignoreversion
Source: "{#PayloadDir}\{#AdvisorPackage}\clamps.json"; DestDir: "{app}\{#AdvisorPackage}"; Flags: ignoreversion
Source: "{#PayloadDir}\{#AdvisorPackage}\ood.json"; DestDir: "{app}\{#AdvisorPackage}"; Flags: ignoreversion
#endif


[InstallDelete]
; Earlier releases kept each sidecar as one program beside the app. The sidecars folder is
; replaced whole, so no file a previous version shipped is left in it.
Type: files; Name: "{app}\chudware-worker.exe"
Type: files; Name: "{app}\chudware-mcp.exe"
Type: filesandordirs; Name: "{app}\sidecars"
; Browser files that only earlier releases had.
Type: files; Name: "{app}\chudware_cef_helper.exe"
Type: files; Name: "{app}\libEGL.dll"
Type: files; Name: "{app}\libGLESv2.dll"

; The same file types as services/installer/setup_file_assoc.py: .step+ opens in Chudware,
; and the interchange formats offer it under "Open with" without taking over their default.
; ",1" is chudware.exe's document icon.
[Registry]
Root: HKCU; Subkey: "Software\Classes\Chudware.stepplus"; ValueType: string; ValueData: "Chudware Document"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\Chudware.stepplus"; ValueType: string; ValueName: "FriendlyTypeName"; ValueData: "Chudware Document"
Root: HKCU; Subkey: "Software\Classes\Chudware.stepplus\DefaultIcon"; ValueType: string; ValueData: "{app}\chudware.exe,1"
Root: HKCU; Subkey: "Software\Classes\Chudware.stepplus\shell\open\command"; ValueType: string; ValueData: """{app}\chudware.exe"" ""%1"""
Root: HKCU; Subkey: "Software\Classes\Chudware.document"; ValueType: string; ValueData: "Chudware Model"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\Chudware.document"; ValueType: string; ValueName: "FriendlyTypeName"; ValueData: "Chudware Model"
Root: HKCU; Subkey: "Software\Classes\Chudware.document\DefaultIcon"; ValueType: string; ValueData: "{app}\chudware.exe,1"
Root: HKCU; Subkey: "Software\Classes\Chudware.document\shell\open\command"; ValueType: string; ValueData: """{app}\chudware.exe"" ""%1"""
Root: HKCU; Subkey: "Software\Classes\.step+"; ValueType: string; ValueData: "Chudware.stepplus"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.step+\OpenWithProgids"; ValueType: string; ValueName: "Chudware.stepplus"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.step\OpenWithProgids"; ValueType: string; ValueName: "Chudware.document"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.stp\OpenWithProgids"; ValueType: string; ValueName: "Chudware.document"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.iges\OpenWithProgids"; ValueType: string; ValueName: "Chudware.document"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.igs\OpenWithProgids"; ValueType: string; ValueName: "Chudware.document"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.brep\OpenWithProgids"; ValueType: string; ValueName: "Chudware.document"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.stl\OpenWithProgids"; ValueType: string; ValueName: "Chudware.document"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Classes\.3mf\OpenWithProgids"; ValueType: string; ValueName: "Chudware.document"; Flags: uninsdeletevalue

[Tasks]
; Unchecked so a silent in-app update never brings back a shortcut the user deleted.
Name: desktopicon; Description: "{cm:CreateDesktopIcon}"; Flags: unchecked
Name: noupdatecheck; Description: "Do not check GitHub for new versions automatically"; Flags: unchecked

[Code]
// First-use setup, done here so the first launch has nothing left to do: the worker
// sidecar's service modules load (and get their antivirus scan), and the copilot runtime
// (omp) and every helper program the features use are installed from their official
// downloads, with nothing to click (AGENTS.md, "Releases"). A silent install leaves the
// helper programs to the app's background setup, and an update leaves all of it to the app:
// someone is waiting for the app to come back. Whatever this cannot finish (no network, say) the app finishes when it
// starts, so a failure is only logged. compiled_entry.py bounds the time it takes.
var
  Updating: Boolean;  // a silent install over an installed Chudware: the in-app updater

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Updating := WizardSilent and FileExists(ExpandConstant('{app}\chudware.exe'));
  Result := '';
end;

// The updater in 0.3.9 and earlier runs this with /SILENT, which shows the Installing page.
// Say what is happening instead of looking like Setup. Later versions use /VERYSILENT and
// show their own window.
procedure CurPageChanged(CurPageID: Integer);
begin
  if Updating and (CurPageID = wpInstalling) then
  begin
    WizardForm.Caption := 'Updating Chudware';
    WizardForm.PageNameLabel.Caption := 'Updating Chudware';
    WizardForm.PageDescriptionLabel.Caption := 'Chudware reopens when the update is done.';
    WizardForm.FilenameLabel.Visible := False;
    WizardForm.CancelButton.Visible := False;
  end;
end;

procedure ShowSetupProgress(const S: String; const Error, FirstLine: Boolean);
begin
  Log(S);
  if Pos('setup:', S) = 1 then
    WizardForm.FilenameLabel.Caption := Copy(S, 7, Length(S) - 6);
end;

procedure PrepareFirstUse();
var
  ResultCode: Integer;
  OldStyle: TNewProgressBarStyle;
  Arguments: String;
begin
  Arguments := '--module prewarm';
  if WizardSilent then
    Arguments := Arguments + ' --skip-tools';
  WizardForm.StatusLabel.Caption := 'Downloading and setting up everything Chudware needs. This can take a while on a slow connection...';
  WizardForm.FilenameLabel.Caption := 'Loading the services';
  OldStyle := WizardForm.ProgressGauge.Style;
  WizardForm.ProgressGauge.Style := npbstMarquee;
  try
    if not ExecAndLogOutput(ExpandConstant('{app}\sidecars\chudware-worker.exe'), Arguments, ExpandConstant('{app}'),
                            SW_HIDE, ewWaitUntilTerminated, ResultCode, @ShowSetupProgress) then
      Log('First-use setup could not start: ' + SysErrorMessage(ResultCode))
    else if ResultCode <> 0 then
      Log('First-use setup finished with exit code ' + IntToStr(ResultCode) + '; the app completes it when it starts')
    else
      Log('First-use setup finished');
  finally
    WizardForm.ProgressGauge.Style := OldStyle;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  DataDir: String;
begin
  if (CurStep = ssPostInstall) and not Updating then
    PrepareFirstUse();
  // Chudware reads this marker; File > About Chudware > "Check for updates automatically" changes it.
  if (CurStep = ssPostInstall) and WizardIsTaskSelected('noupdatecheck') then
  begin
    DataDir := ExpandConstant('{userappdata}\Chudware');
    if not (ForceDirectories(DataDir) and SaveStringToFile(DataDir + '\update-checks-off', '', False)) then
      MsgBox('Automatic update checks could not be turned off. Turn them off in Chudware under File > About Chudware.', mbError, MB_OK);
  end;
end;

function InitializeUninstall(): Boolean;
var
  ResultCode: Integer;
  Started: Boolean;
  HelperPath: String;
  HelperCopy: String;
begin
  Result := False;
  HelperPath := ExpandConstant('{app}\chudware-uninstall-helper.exe');
  if not FileExists(HelperPath) then
  begin
    SuppressibleMsgBox('The signed Chudware uninstall helper is missing. Nothing was removed.', mbError, MB_OK, IDOK);
    Exit;
  end;
  HelperCopy := ExpandConstant('{tmp}\chudware-uninstall-helper.exe');
  if not FileCopy(HelperPath, HelperCopy, False) then
  begin
    SuppressibleMsgBox('The signed Chudware uninstall helper could not be staged. Nothing was removed.', mbError, MB_OK, IDOK);
    Exit;
  end;
  try
    if CompareText(GetSHA256OfFile(HelperCopy), '{#UninstallHelperSha256}') <> 0 then
    begin
      SuppressibleMsgBox('The signed Chudware uninstall helper was modified. Nothing was removed.', mbError, MB_OK, IDOK);
      Exit;
    end;
  except
    SuppressibleMsgBox('The signed Chudware uninstall helper could not be verified. Nothing was removed.', mbError, MB_OK, IDOK);
    Exit;
  end;
  Started := Exec(HelperCopy,
    '--uninstall ' + AddQuotes(ExpandConstant('{app}')),
    '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Result := Started and (ResultCode = 0);
  if not Result then
    SuppressibleMsgBox(
      'Chudware could not verify or safely remove the signed payload. No unverified path was removed.',
      mbError, MB_OK, IDOK);
end;

[UninstallDelete]
Type: filesandordirs; Name: "{userappdata}\Chudware\tools"
; Downloaded updates, and the updater's backup of the previous version.
Type: filesandordirs; Name: "{userappdata}\Chudware\updates"
Type: filesandordirs; Name: "{localappdata}\Chudware\updates"
Type: filesandordirs; Name: "{localappdata}\Chudware\cache"

[Icons]
Name: "{group}\Chudware"; Filename: "{app}\chudware.exe"; Comment: "Parametric CAD"
Name: "{autodesktop}\Chudware"; Filename: "{app}\chudware.exe"; Comment: "Parametric CAD"; Tasks: desktopicon
Name: "{group}\Uninstall Chudware"; Filename: "{uninstallexe}"

[Run]
; skipifsilent: the in-app updater starts Chudware itself.
Filename: "{app}\chudware.exe"; Description: "{cm:LaunchProgram,Chudware}"; Flags: nowait postinstall skipifsilent
