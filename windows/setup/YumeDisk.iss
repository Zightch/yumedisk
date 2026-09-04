; YumeDisk product installer (compiled by windows/setup/build.ps1)
; Version is supplied by build.ps1 via /DMyAppVersion=...
; Local value lives in gitignored windows/setup/version.txt
#ifndef MyAppVersion
  #define MyAppVersion "dev"
#endif
#ifndef HaveWebView2Installer
  #define HaveWebView2Installer "0"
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
Source: "{#SetupHelperExe}"; DestDir: "{app}"; DestName: "setup-helper.exe"; Flags: ignoreversion
Source: "{#SetupHelperExe}"; DestName: "setup-helper.exe"; Flags: dontcopy
Source: "{#DriversRoot}\*"; DestDir: "{app}\drivers"; Flags: ignoreversion recursesubdirs createallsubdirs
#if HaveWebView2Installer == "1"
Source: "{#WebView2Installer}"; DestDir: "{tmp}"; DestName: "MicrosoftEdgeWebView2RuntimeInstallerX64.exe"; Flags: deleteafterinstall
#endif

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\Uninstall {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"

[Code]
var
  CompletedDrivers: Boolean;
  CompletedProtocol: Boolean;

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
  ExtractTemporaryFile('setup-helper.exe');
  Result := FileExists(TmpHelper);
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
  InstallerPath := ExpandConstant('{tmp}\MicrosoftEdgeWebView2RuntimeInstallerX64.exe');
  Result := Exec(InstallerPath, '/silent /install', '', SW_HIDE, ewWaitUntilTerminated, ResultCode)
            and (ResultCode = 0);
#else
  MsgBox('WebView2 Runtime is required but the offline installer was not bundled.'#13#10 +
         'Install WebView2 Evergreen Runtime and re-run setup, or place'#13#10 +
         'MicrosoftEdgeWebView2RuntimeInstallerX64.exe under windows\setup\vendor\.',
         mbError, MB_OK);
  Result := False;
#endif
end;

procedure RollbackInstall;
begin
  if CompletedProtocol then
  begin
    if FileExists(AppHelper) then
      RunHelperFile(AppHelper, 'unregister-protocol', 'Rollback: unregister-protocol failed')
    else if EnsureTmpHelper then
      RunHelperFile(TmpHelper, 'unregister-protocol', 'Rollback: unregister-protocol failed');
    CompletedProtocol := False;
  end;
  if CompletedDrivers then
  begin
    if FileExists(AppHelper) then
      RunHelperFile(AppHelper, 'unconfigure --app-dir ' + QuoteArg(ExpandConstant('{app}')),
                    'Rollback: unconfigure failed')
    else if EnsureTmpHelper then
      RunHelperFile(TmpHelper, 'unconfigure --app-dir ' + QuoteArg(ExpandConstant('{app}')),
                    'Rollback: unconfigure failed');
    CompletedDrivers := False;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  NeedsRestart := False;
  CompletedDrivers := False;
  CompletedProtocol := False;
  Result := '';

  if not EnsureTmpHelper then
  begin
    Result := 'Failed to extract setup-helper.exe';
    Exit;
  end;

  // Clean residue before new files are copied.
  if not RunHelperFile(TmpHelper, 'preclean --app-dir ' + QuoteArg(ExpandConstant('{app}')),
                       'preclean failed') then
    Result := 'Failed to clean previous YumeDisk residue. Resolve manually and retry.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
  begin
    WizardForm.StatusLabel.Caption := 'Checking WebView2 runtime...';
    if not EnsureWebView2 then
    begin
      RollbackInstall;
      RaiseException('Failed to ensure WebView2 runtime.');
    end;

    WizardForm.StatusLabel.Caption := 'Installing drivers and certificate...';
    if not RunHelperFile(AppHelper, 'configure --app-dir ' + QuoteArg(ExpandConstant('{app}')),
                         'configure failed') then
    begin
      RollbackInstall;
      RaiseException('Failed to install drivers/certificate.');
    end;
    CompletedDrivers := True;

    WizardForm.StatusLabel.Caption := 'Registering yumedisk:// protocol...';
    if not RunHelperFile(
        AppHelper,
        'register-protocol --exe ' + QuoteArg(ExpandConstant('{app}\{#MyAppExeName}')),
        'register-protocol failed') then
    begin
      RollbackInstall;
      RaiseException('Failed to register yumedisk:// protocol.');
    end;
    CompletedProtocol := True;

    WizardForm.StatusLabel.Caption := 'Installation completed.';
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ResultCode: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    if FileExists(AppHelper) then
    begin
      Exec(AppHelper, 'unregister-protocol', ExpandConstant('{app}'),
           SW_HIDE, ewWaitUntilTerminated, ResultCode);
      Exec(AppHelper, 'unconfigure --app-dir ' + QuoteArg(ExpandConstant('{app}')),
           ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, ResultCode);
    end;
  end;
end;
