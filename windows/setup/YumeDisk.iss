; YumeDisk product installer (compiled by windows/setup/build.ps1)
; Version is supplied by build.ps1 via /DMyAppVersion=...
; Local value lives in gitignored windows/setup/config.txt (version=...)
#ifndef MyAppVersion
  #define MyAppVersion "dev"
#endif
#ifndef HaveWebView2Installer
  #define HaveWebView2Installer "0"
#endif
#ifndef DriverComponentVersion
  #define DriverComponentVersion ""
#endif
#ifndef PluginsDir
  #define PluginsDir ""
#endif

#define MyAppName "YumeDisk"
#define MyAppPublisher "yumedisk"
#define MyAppExeName "tauri-client.exe"
#define MyAppId "YumeDisk.Product"

[Setup]
AppId={#MyAppId}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf64}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputBaseFilename=YumeDisk-Setup-{#MyAppVersion}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#MyAppExeName}
CloseApplications=yes
SetupLogging=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Files]
Source: "{#TauriClientExe}"; DestDir: "{app}"; DestName: "{#MyAppExeName}"; Flags: ignoreversion
#if PluginsDir != ""
Source: "{#PluginsDir}\yumedisk-img.*.dll"; DestDir: "{app}"; Flags: ignoreversion
#endif
Source: "{#SetupHelperExe}"; DestName: "setup-helper.exe"; Flags: dontcopy
Source: "{#DriversRoot}\*"; DestDir: "{tmp}\payload\drivers"; Flags: dontcopy recursesubdirs
Source: "{tmp}\payload\drivers\*"; DestDir: "{app}\drivers"; Flags: external ignoreversion recursesubdirs createallsubdirs
Source: "{#SetupHelperExe}"; DestDir: "{app}"; DestName: "setup-helper.exe"; Flags: ignoreversion
#if HaveWebView2Installer == "1"
Source: "{#WebView2Installer}"; DestDir: "{tmp}"; DestName: "MicrosoftEdgeWebView2RuntimeInstallerX64.exe"; Flags: dontcopy
#endif

[InstallDelete]
Type: files; Name: "{app}\drivers\YumeDiskDriver.cer"
Type: files; Name: "{app}\drivers\YumeDiskSCSI\YumeDiskDisk.inf"
Type: files; Name: "{app}\drivers\YumeDiskSCSI\YumeDiskDisk.cat"
Type: files; Name: "{app}\drivers\YumeDiskDisk\YumeDiskDisk.inf"
Type: files; Name: "{app}\drivers\YumeDiskDisk\YumeDiskDisk.cat"

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\Uninstall {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"

[Code]
var
  ActiveHelper: String;
  BackupDir: String;
  RestorePending: Boolean;

function QuoteArg(const Value: String): String;
begin
  Result := '"' + Value + '"';
end;

function RunHelperFile(const ExePath, Args, FailMessage: String): Boolean;
var
  ResultCode: Integer;
begin
  Log('Running: ' + ExePath + ' ' + Args);
  if not Exec(ExePath, Args, ExtractFilePath(ExePath), SW_HIDE, ewWaitUntilTerminated, ResultCode) then
  begin
    Log(FailMessage + ' (exec failed)');
    Result := False;
    Exit;
  end;
  if ResultCode <> 0 then
  begin
    Log(FailMessage + ' (exit=' + IntToStr(ResultCode) + ')');
    Result := False;
    Exit;
  end;
  Result := True;
end;

function TmpHelper: String;
begin
  Result := ExpandConstant('{tmp}\setup-helper.exe');
end;

function AppHelper: String;
begin
  Result := ExpandConstant('{app}\setup-helper.exe');
end;

function EnsureTmpHelper: Boolean;
begin
  if not FileExists(TmpHelper) then
    ExtractTemporaryFile('setup-helper.exe');
  if FileExists(TmpHelper) then
  begin
    ActiveHelper := TmpHelper;
    Result := True;
    Exit;
  end;
  Result := False;
end;

function ReadTrimmedFile(const FileName: String): String;
var
  Contents: AnsiString;
  Text: String;
begin
  Result := '';
  if LoadStringFromFile(FileName, Contents) then
  begin
    Text := Contents;
    Result := Trim(Text);
  end;
end;

function QueryInstalledDriverVersion: String;
var
  ResultCode: Integer;
  VersionPath: String;
begin
  Result := '';
  if not EnsureTmpHelper then
  begin
    Log('setup-helper.exe unavailable; skipping the driver version check');
    Exit;
  end;

  VersionPath := ExpandConstant('{tmp}\yumedisk-driver-version.txt');
  DeleteFile(VersionPath);
  if not Exec(ActiveHelper, 'driver-version --out ' + QuoteArg(VersionPath),
              '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then
  begin
    Log('driver-version query could not be started');
    Exit;
  end;
  if ResultCode = 0 then
    Result := ReadTrimmedFile(VersionPath);
  DeleteFile(VersionPath);
end;

function InitializeSetup: Boolean;
var
  InstalledVersion: String;
  ExpectedVersion: String;
  InstalledText: String;
begin
  Result := False;

  // Opening the KMDF control device is exclusive: the driver rejects the open
  // with ERROR_SHARING_VIOLATION while any process still holds it. This covers
  // tauri-client, rust-cli and diagnostic tools alike.
  InstalledVersion := QueryInstalledDriverVersion;

  if InstalledVersion = 'busy' then
  begin
    SuppressibleMsgBox('The YumeDisk driver is in use by another process.'#13#10 +
           'Close the YumeDisk client or any tool using the driver, then run setup again.',
           mbError, MB_OK, IDOK);
    Exit;
  end;

  ExpectedVersion := '{#DriverComponentVersion}';
  if ExpectedVersion = '' then
  begin
    Result := True;
    Exit;
  end;

  if InstalledVersion = '' then
  begin
    SuppressibleMsgBox('Could not query the installed driver.', mbError, MB_OK, IDOK);
    Exit;
  end;
  if InstalledVersion = 'none' then
  begin
    Result := True;
    Exit;
  end;

  if CompareText(InstalledVersion, ExpectedVersion) = 0 then
  begin
    Result := True;
    Exit;
  end;

  if InstalledVersion = 'unknown' then
    InstalledText := 'unknown (the installed driver did not answer the version query)'
  else
    InstalledText := InstalledVersion;

  if SuppressibleMsgBox('Installed YumeDisk driver version: ' + InstalledText + #13#10 +
            'Driver version in this package: ' + ExpectedVersion + #13#10#13#10 +
            'Uninstall the installed driver version before installing this one?',
            mbConfirmation, MB_YESNO, IDNO) <> IDYES then
    Exit;

  // Defer removal until the user commits to installing.
  Result := True;
end;

function IsWebView2Installed: Boolean;
var
  Value: String;
begin
  Result := False;
  if RegQueryStringValue(HKLM, 'SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}', 'pv', Value)
     and (Value <> '') and (Value <> '0.0.0.0') then
  begin
    Result := True;
    Exit;
  end;
  if RegQueryStringValue(HKLM, 'SOFTWARE\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}', 'pv', Value)
     and (Value <> '') and (Value <> '0.0.0.0') then
  begin
    Result := True;
    Exit;
  end;
  if RegQueryStringValue(HKCU, 'SOFTWARE\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}', 'pv', Value)
     and (Value <> '') and (Value <> '0.0.0.0') then
    Result := True;
end;

function EnsureWebView2: Boolean;
#if HaveWebView2Installer == "1"
var
  ResultCode: Integer;
  InstallerPath: String;
#endif
begin
  if IsWebView2Installed then
  begin
    Result := True;
    Exit;
  end;

#if HaveWebView2Installer == "1"
  ExtractTemporaryFile('MicrosoftEdgeWebView2RuntimeInstallerX64.exe');
  InstallerPath := ExpandConstant('{tmp}\MicrosoftEdgeWebView2RuntimeInstallerX64.exe');
  Result := Exec(InstallerPath, '/silent /install', '', SW_HIDE, ewWaitUntilTerminated, ResultCode)
            and (ResultCode = 0);
#else
  SuppressibleMsgBox('WebView2 Runtime is required but the offline installer was not bundled.'#13#10 +
         'Install WebView2 Evergreen Runtime and re-run setup, or place'#13#10 +
         'MicrosoftEdgeWebView2RuntimeInstallerX64.exe under windows\setup\vendor\.',
         mbError, MB_OK, IDOK);
  Result := False;
#endif
end;

function Upgrade(const Action: String): Boolean;
begin
  Result := RunHelperFile(ActiveHelper, Action + ' --app-dir ' + QuoteArg(ExpandConstant('{app}')) +
    ' --backup-dir ' + QuoteArg(BackupDir), Action + ' failed');
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  DriverState: String;
begin
  NeedsRestart := False;
  Result := '';

  if not EnsureTmpHelper then
  begin
    Result := 'Failed to extract setup-helper.exe';
    Exit;
  end;

  DriverState := QueryInstalledDriverVersion;
  if (DriverState = 'busy') or (DriverState = '') then
  begin
    Result := 'Close applications using the YumeDisk driver and retry.';
    Exit;
  end;
  if not EnsureWebView2 then
  begin
    Result := 'Failed to ensure WebView2 runtime.';
    Exit;
  end;
  if RestorePending then
  begin
    Result := 'The previous restore did not complete. Exit Setup and check the setup log.';
    Exit;
  end;
  ExtractTemporaryFiles('{tmp}\payload\drivers\*');
  BackupDir := ExpandConstant('{tmp}\previous');
  if DirExists(BackupDir) and not DelTree(BackupDir, True, True, True) then
  begin
    Result := 'Failed to reset the previous backup.';
    Exit;
  end;
  if not Upgrade('backup') then
  begin
    Result := 'Could not back up the current installation. No drivers have been removed.';
    Exit;
  end;
  RestorePending := True;
  if not Upgrade('apply') or not CreateDir(BackupDir + '\copying') then
  begin
    RestorePending := not Upgrade('restore');
    Result := 'Failed to switch the YumeDisk drivers or protocol.';
    if RestorePending then
      Result := Result + ' Automatic recovery failed. Exit Setup and check the setup log.';
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
    RestorePending := False;
end;

procedure DeinitializeSetup;
var
  Recovery: String;
begin
  if not RestorePending then Exit;
  if Upgrade('restore') then Exit;
  Recovery := ExpandConstant('{commonappdata}\YumeDisk-Recovery-') + GetDateTimeString('yyyymmddhhnnss', '', '');
  if not RenameFile(BackupDir, Recovery) then
    Recovery := 'Could not retain the backup. Check the setup log.';
  SuppressibleMsgBox('YumeDisk could not completely restore the previous installation.'#13#10 +
    Recovery, mbError, MB_OK, IDOK);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    if not FileExists(AppHelper) then
    begin
      SuppressibleMsgBox('setup-helper.exe is missing. The driver and protocol could not be removed.',
             mbError, MB_OK, IDOK);
      Abort;
    end;
    if not RunHelperFile(AppHelper,
                         'unconfigure --app-dir ' + QuoteArg(ExpandConstant('{app}')),
                         'unconfigure failed') then
    begin
      SuppressibleMsgBox('Failed to remove the YumeDisk driver. Uninstall has been stopped.',
             mbError, MB_OK, IDOK);
      Abort;
    end;
    if not RunHelperFile(AppHelper, 'unregister-protocol', 'unregister-protocol failed') then
    begin
      SuppressibleMsgBox('Failed to remove the YumeDisk protocol registration. Uninstall has been stopped.',
             mbError, MB_OK, IDOK);
      Abort;
    end;
  end;
end;
