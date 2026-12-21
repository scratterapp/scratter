; The Windows installer (#409), an Inno Setup 6 script. The `installer` target
; in CMakeLists.txt next to this file builds it and passes in every name with
; /D, so the app's name is written down once, in the root CMakeLists.txt.
;
; It installs for the current user, into the folder `cmake --install` uses, and
; needs no admin rights. Installing over an older version replaces it.
;
; It ships no WebView2 runtime, no Widevine and no tokens. Windows 11 comes with
; WebView2 and most Windows 10 PCs have it; where it's missing, setup downloads
; Microsoft's own installer for it and runs that.

#if !Defined(AppName) || !Defined(AppVersion) || !Defined(AppUserModelId) || !Defined(DataName)
  #error Build this with the "installer" target, which passes the names in
#endif

[Setup]
; Windows finds the installed copy by this, so it must never change.
AppId={#AppUserModelId}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
VersionInfoVersion={#AppVersion}
AppPublisher={#AppName}
AppPublisherURL=https://github.com/scratterapp/scratter
PrivilegesRequired=lowest
DefaultDirName={userpf}\{#AppName}
; One screen with an Install button, then the progress bar, then the app opens.
; /DIR=<folder> on the command line still installs somewhere else.
DisableWelcomePage=yes
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableFinishedPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
; An upgrade can't replace programs that are running. Setup lists them and asks
; first; "force" because the daemon has no window to send a close message to.
CloseApplications=force
RestartApplications=no
SetupIconFile={#IconFile}
UninstallDisplayIcon={app}\{#UiName}
WizardStyle=modern
Compression=lzma2
SolidCompression=yes
OutputDir={#OutputDir}
; No version in the name, so one download link always gets the newest release.
OutputBaseFilename={#AppName}Setup

[Files]
Source: "{#DaemonFile}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#UiFile}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"; Flags: ignoreversion
Source: "{#SourceDir}\LEGAL.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#NoticesFile}"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
; The AppUserModelID is how Windows finds the name and icon for the media
; flyout, as in make-shortcut.ps1.
Name: "{userprograms}\{#AppName}"; Filename: "{app}\{#UiName}"; WorkingDir: "{app}"; Comment: "{#AppName}, an Apple Music player"; AppUserModelID: "{#AppUserModelId}"

[Run]
Filename: "{app}\{#UiName}"; WorkingDir: "{app}"; Flags: nowait skipifsilent

[Code]
const
  // The WebView2 runtime's ID in Edge's updater, and Microsoft's permanent link
  // to the small installer for it. Both are from Microsoft's "Distribute your
  // app and the WebView2 Runtime".
  WebView2Key = 'Software\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}';
  WebView2Url = 'https://go.microsoft.com/fwlink/p/?LinkId=2124703';

function HasWebView2In(const RootKey: Integer): Boolean;
var
  Version: String;
begin
  // The updater leaves an empty or 0.0.0.0 version behind for a removed runtime.
  Result := RegQueryStringValue(RootKey, WebView2Key, 'pv', Version) and
            (Version <> '') and (Version <> '0.0.0.0');
end;

function HasWebView2: Boolean;
begin
  // Installed for everyone (Edge's updater is a 32-bit program) or for this user.
  Result := HasWebView2In(HKLM32) or HasWebView2In(HKCU);
end;

// Runs after "Install" is clicked and before any file is copied. Text returned
// from here is shown and stops the install.
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  ExitCode: Integer;
begin
  Result := '';
  if HasWebView2 then
    Exit;
  WizardForm.PreparingLabel.Caption := 'Getting Microsoft Edge WebView2, which plays the music...';
  WizardForm.PreparingLabel.Visible := True;
  try
    DownloadTemporaryFile(WebView2Url, 'webview2-setup.exe', '', nil);
    Exec(ExpandConstant('{tmp}\webview2-setup.exe'), '/silent /install', '', SW_HIDE,
         ewWaitUntilTerminated, ExitCode);
  except
    Log('WebView2: ' + GetExceptionMessage);
  end;
  if not HasWebView2 then
    Result := '{#AppName} needs Microsoft Edge WebView2, and it could not be installed. ' +
              'Check your internet connection and try again, or get it from Microsoft: ' +
              'https://developer.microsoft.com/microsoft-edge/webview2/';
end;

// A running program's file can't be opened for writing.
function IsRunning(const Path: String): Boolean;
var
  Stream: TFileStream;
begin
  Result := False;
  if not FileExists(Path) then
    Exit;
  try
    Stream := TFileStream.Create(Path, fmOpenReadWrite or fmShareExclusive);
    Stream.Free;
  except
    Result := True;
  end;
end;

function AnyRunning: Boolean;
begin
  Result := IsRunning(ExpandConstant('{app}\{#DaemonName}')) or
            IsRunning(ExpandConstant('{app}\{#UiName}'));
end;

// Stops the programs in this folder, matched by full path, so a copy installed
// or built somewhere else keeps playing.
procedure StopPrograms;
var
  Folder: String;
  ExitCode: Integer;
begin
  Folder := ExpandConstant('{app}');
  StringChangeEx(Folder, '''', '''''', True);
  Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
       '-NoProfile -NonInteractive -Command "Get-Process | Where-Object { $_.Path -in ''' +
       Folder + '\{#DaemonName}'', ''' + Folder + '\{#UiName}'' } | Stop-Process -Force"',
       '', SW_HIDE, ewWaitUntilTerminated, ExitCode);
  Sleep(500); // Windows lets go of the files a moment after the programs end
end;

function InitializeUninstall: Boolean;
begin
  Result := True;
  if not AnyRunning then
    Exit;
  if SuppressibleMsgBox('{#AppName} is running. Stop it and uninstall?', mbConfirmation, MB_YESNO,
                        IDYES) = IDYES then
    StopPrograms;
  Result := not AnyRunning;
end;

procedure ForgetSecret(const Name: String);
var
  ExitCode: Integer;
begin
  Exec(ExpandConstant('{sys}\cmdkey.exe'), '/delete:{#DataName}/' + Name, '', SW_HIDE,
       ewWaitUntilTerminated, ExitCode);
end;

// The sign-in stays unless the user says otherwise, and always stays in a
// silent uninstall. The names are the ones in credential_vault.hpp, and the
// folder is the one the daemon keeps its WebView2 profile in.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep <> usPostUninstall then
    Exit;
  if SuppressibleMsgBox('Also remove your Apple Music sign-in and {#AppName}''s other saved data ' +
                        'from this PC?', mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) <> IDYES then
    Exit;
  ForgetSecret('music-user-token');
  ForgetSecret('developer-token');
  DelTree(ExpandConstant('{localappdata}\{#DataName}'), True, True, True);
end;
