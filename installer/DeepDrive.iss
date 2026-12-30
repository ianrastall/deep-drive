; Installs Deep Drive for the current user. Made by build.ps1, which supplies Version and Payload.
; With /DTest it gets a name and identity of its own, so that a trial never touches the real one.
#ifdef Test
  #define Name "Deep Drive Test"
  #define Id "6D0E3C0B-7F0A-4B52-9C58-0D7D5B1B7E11"
  #define Model "Oberon.DeepDrive.Test"
#else
  #define Name "Deep Drive"
  #define Id "B1B6C1F4-3E0D-4E57-8E8C-52E1A4C7D9A3"
  #define Model "Oberon.DeepDrive"
#endif

[Setup]
; The AppId never changes, so that a new version updates the one that is there.
AppId={{{#Id}}
AppName={#Name}
AppVersion={#Version}
AppVerName={#Name} {#Version}
AppPublisher=Oberon
AppPublisherURL=https://github.com/ianrastall/deep-drive
VersionInfoVersion={#Version}
UninstallDisplayName={#Name}
UninstallDisplayIcon={app}\file-db.exe
DefaultDirName={localappdata}\Programs\{#Name}
DisableProgramGroupPage=yes
DisableDirPage=auto
DisableReadyPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
OutputBaseFilename={#StringChange(Name, " ", "")}Setup
SetupIconFile=..\src\app.ico
WizardStyle=modern dark windows11
; Deep Drive closes itself, see below. This is for whatever else has a file open.
CloseApplications=yes
RestartApplications=no
SolidCompression=yes
Compression=lzma2/max

[InstallDelete]
Type: filesandordirs; Name: "{app}\licences"

[Files]
Source: "{#Payload}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs

[Icons]
Name: "{userprograms}\{#Name}"; Filename: "{app}\file-db.exe"; WorkingDir: "{app}"; AppUserModelID: "{#Model}"; Comment: "Files and folders, with instant search"

[Run]
Filename: "{app}\file-db.exe"; Description: "Open {#Name}"; Flags: postinstall nowait skipifsilent

[Code]
function Ask(What: String; Wait: TExecWait): Boolean;
var
  Code: Integer;
begin
  Result := Exec(ExpandConstant('{app}\file-db.exe'), What, ExpandConstant('{tmp}'), SW_HIDE, Wait, Code) and
            ((Wait = ewNoWait) or (Code = 0));
end;

{ Only a copy that was installed knows these commands. }
function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  if FileExists(ExpandConstant('{app}\file-db.exe')) and FileExists(ExpandConstant('{app}\unins000.exe')) then
    if not Ask('--setup-close', ewWaitUntilTerminated) then
      Result := 'Deep Drive is still busy, perhaps with copying files. Please wait until it has finished, and then try again.';
end;

procedure CurStepChanged(Step: TSetupStep);
begin
  if Step = ssPostInstall then Ask('--setup-done', ewNoWait);
end;

{ File Explorer opens folders again before anything is removed. Should that fail, everything stays. }
procedure CurUninstallStepChanged(Step: TUninstallStep);
begin
  if (Step = usUninstall) and FileExists(ExpandConstant('{app}\file-db.exe')) then
    if not Ask('--setup-remove', ewWaitUntilTerminated) then
    begin
      SuppressibleMsgBox('Deep Drive is still busy, or could not hand folders back to File Explorer. Nothing was removed. Please close it, and then try again.', mbError, MB_OK, IDOK);
      Abort;
    end;
end;
