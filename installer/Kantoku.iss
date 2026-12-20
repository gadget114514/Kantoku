; ---------------------------------------------------------------------------
; Kantoku installer (Inno Setup 6)
;
; Build directly:
;   ISCC.exe installer\Kantoku.iss
;
; Build a full release installer (compiles the binaries first):
;   powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
;
; Optional preprocessor defines (pass with /Dname=value):
;   AppVersion  Product version shown by the installer (default: 0.0.8)
;   ReleaseDir  Directory containing the staged binaries
;   OutputDir   Directory that receives the generated setup executable
; ---------------------------------------------------------------------------

#ifndef AppVersion
  #define AppVersion "0.0.8"
#endif

#ifndef AppName
  #define AppName "Kantoku"
#endif

#ifndef AppPublisher
  #define AppPublisher "Kantoku Project"
#endif

#ifndef AppURL
  #define AppURL "https://github.com/gadget114514/Kantoku"
#endif

; Staged release payload. scripts\package-windows.ps1 fills this directory and
; passes an absolute path; the default keeps a plain ISCC invocation working
; after the script has staged the files once. Paths in [Setup] are resolved
; against SourceDir, so the default output directory climbs back out of it.
#ifndef ReleaseDir
  #define ReleaseDir "..\dist\win64"
#endif

#ifndef OutputDir
  #define OutputDir ".."
#endif

[Setup]
AppId={{7A2F7862-0876-452F-A44A-1B6BF3E665DE}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppURL}
AppSupportURL={#AppURL}/issues
AppUpdatesURL={#AppURL}/releases
DefaultDirName={autopf}\Kantoku
DefaultGroupName=Kantoku
DisableProgramGroupPage=yes
LicenseFile=LICENSE
OutputDir={#OutputDir}
OutputBaseFilename=Kantoku-{#AppVersion}-x64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=dialog
ChangesEnvironment=yes
CloseApplications=yes
RestartApplications=no
UninstallDisplayIcon={app}\kantoku.exe
SetupIconFile=..\..\images\appicon2.ico
VersionInfoVersion={#AppVersion}
VersionInfoCompany={#AppPublisher}
VersionInfoDescription={#AppName} Setup
VersionInfoProductName={#AppName}
SourceDir={#ReleaseDir}

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "japanese"; MessagesFile: "compiler:Languages\Japanese.isl"
Name: "spanish"; MessagesFile: "compiler:Languages\Spanish.isl"

[CustomMessages]
english.PathGroup=PATH environment variable:
japanese.PathGroup=PATH 環境変数:
spanish.PathGroup=Variable de entorno PATH:
english.AddPathUser=Add Kantoku to the &PATH of the current user
japanese.AddPathUser=現在のユーザーの &PATH に Kantoku を追加
spanish.AddPathUser=Agregar Kantoku al &PATH del usuario actual
english.AddPathSystem=Add Kantoku to the &system PATH (all users, requires administrator)
japanese.AddPathSystem=&システム PATH（全ユーザー）に Kantoku を追加（管理者権限が必要）
spanish.AddPathSystem=Agregar Kantoku al &PATH del sistema (todos los usuarios, requiere administrador)

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "addpathuser"; Description: "{cm:AddPathUser}"; GroupDescription: "{cm:PathGroup}"
Name: "addpathsystem"; Description: "{cm:AddPathSystem}"; GroupDescription: "{cm:PathGroup}"; Flags: unchecked; Check: IsAdminInstallMode

[Files]
Source: "kantoku.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "kantoku-cli.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "ktk.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "kantoku-replay.exe"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "free-llm-list.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "awesome-free-ai-apis.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "predefined-ai-apis.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "builtin-providers.json"; DestDir: "{app}"; Flags: ignoreversion
Source: "local-llm-apis.json"; DestDir: "{app}"; Flags: ignoreversion
Source: "plugins\*"; DestDir: "{app}\plugins"; Flags: ignoreversion recursesubdirs createallsubdirs skipifsourcedoesntexist
Source: "skills\*"; DestDir: "{app}\skills"; Flags: ignoreversion recursesubdirs createallsubdirs skipifsourcedoesntexist
Source: "misc\*"; DestDir: "{app}\misc"; Flags: ignoreversion recursesubdirs createallsubdirs skipifsourcedoesntexist
Source: "LICENSE"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\Kantoku"; Filename: "{app}\kantoku.exe"
Name: "{autodesktop}\Kantoku"; Filename: "{app}\kantoku.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\kantoku.exe"; Description: "{cm:LaunchProgram,Kantoku}"; Flags: nowait postinstall skipifsilent

[Code]
const
  UserEnvSubKey = 'Environment';
  SystemEnvSubKey = 'SYSTEM\CurrentControlSet\Control\Session Manager\Environment';
  WebView2ClientId = '{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}';

function PathRootKey(ForSystem: Boolean): Integer;
begin
  if ForSystem then
    Result := HKLM
  else
    Result := HKCU;
end;

function PathSubKey(ForSystem: Boolean): String;
begin
  if ForSystem then
    Result := SystemEnvSubKey
  else
    Result := UserEnvSubKey;
end;

{ Trim quotes/whitespace and a trailing backslash so that
  "C:\Program Files\Kantoku\", C:\Program Files\Kantoku and
  "C:\PROGRAM FILES\KANTOKU" all compare equal. }
function NormalizePathEntry(const Entry: String): String;
var
  S: String;
begin
  S := Trim(Entry);
  if (Length(S) >= 2) and (S[1] = '"') and (S[Length(S)] = '"') then
    S := Trim(Copy(S, 2, Length(S) - 2));
  while (Length(S) > 3) and (S[Length(S)] = '\') do
    Delete(S, Length(S), 1);
  Result := S;
end;

function PathHasEntry(const Paths, Dir: String): Boolean;
var
  Rest, Part, Target: String;
  P: Integer;
begin
  Result := False;
  Target := NormalizePathEntry(Dir);
  Rest := Paths;
  repeat
    P := Pos(';', Rest);
    if P > 0 then
    begin
      Part := Copy(Rest, 1, P - 1);
      Rest := Copy(Rest, P + 1, Length(Rest));
    end
    else
    begin
      Part := Rest;
      Rest := '';
    end;
    if CompareText(NormalizePathEntry(Part), Target) = 0 then
    begin
      Result := True;
      Exit;
    end;
  until P = 0;
end;

function AddToPath(ForSystem: Boolean; const Dir: String): Boolean;
var
  Paths, NewPaths, Entry: String;
  RootKey: Integer;
  SubKey: String;
begin
  Result := False;
  RootKey := PathRootKey(ForSystem);
  SubKey := PathSubKey(ForSystem);
  Entry := NormalizePathEntry(Dir);
  if Entry = '' then
    Exit;

  if not RegQueryStringValue(RootKey, SubKey, 'Path', Paths) then
    Paths := '';

  { Never add a duplicate entry (also covers upgrades). }
  if PathHasEntry(Paths, Entry) then
  begin
    Result := True;
    Exit;
  end;

  if Paths = '' then
    NewPaths := Entry
  else if Paths[Length(Paths)] = ';' then
    NewPaths := Paths + Entry
  else
    NewPaths := Paths + ';' + Entry;

  { Preserve expandable (%SystemRoot% etc.) PATH values. }
  Result := RegWriteExpandStringValue(RootKey, SubKey, 'Path', NewPaths);
end;

function RemoveFromPath(ForSystem: Boolean; const Dir: String): Boolean;
var
  Paths, NewPaths, Rest, Part, Target: String;
  P: Integer;
  RootKey: Integer;
  SubKey: String;
  Found: Boolean;
begin
  Result := False;
  RootKey := PathRootKey(ForSystem);
  SubKey := PathSubKey(ForSystem);
  Target := NormalizePathEntry(Dir);
  if Target = '' then
    Exit;

  if not RegQueryStringValue(RootKey, SubKey, 'Path', Paths) then
    Exit;

  NewPaths := '';
  Found := False;
  Rest := Paths;
  repeat
    P := Pos(';', Rest);
    if P > 0 then
    begin
      Part := Copy(Rest, 1, P - 1);
      Rest := Copy(Rest, P + 1, Length(Rest));
    end
    else
    begin
      Part := Rest;
      Rest := '';
    end;

    if CompareText(NormalizePathEntry(Part), Target) = 0 then
      Found := True
    else
    begin
      if NewPaths <> '' then
        NewPaths := NewPaths + ';';
      NewPaths := NewPaths + Part;
    end;
  until P = 0;

  if Found then
    Result := RegWriteExpandStringValue(RootKey, SubKey, 'Path', NewPaths);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  PathUpdated: Boolean;
begin
  if CurStep = ssPostInstall then
  begin
    PathUpdated := True;
    if WizardIsTaskSelected('addpathsystem') then
      PathUpdated := AddToPath(True, ExpandConstant('{app}'))
    else if WizardIsTaskSelected('addpathuser') then
      PathUpdated := AddToPath(False, ExpandConstant('{app}'));

    if not PathUpdated then
      MsgBox('Kantoku was installed, but the PATH environment variable could not be updated.' + #13#10 +
             'You can add the installation directory manually, or re-run Setup as administrator.',
             mbError, MB_OK);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  AppDir: String;
begin
  if CurUninstallStep = usUninstall then
  begin
    AppDir := ExpandConstant('{app}');
    { Remove from both locations where it may have been added. A write to
      HKLM simply fails when the uninstaller is not elevated. }
    RemoveFromPath(False, AppDir);
    RemoveFromPath(True, AppDir);
  end;
end;

function IsWebView2RuntimeInstalled: Boolean;
var
  Version: String;
begin
  Result :=
    RegQueryStringValue(HKLM, 'SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\' + WebView2ClientId, 'pv', Version) or
    RegQueryStringValue(HKLM, 'SOFTWARE\Microsoft\EdgeUpdate\Clients\' + WebView2ClientId, 'pv', Version) or
    RegQueryStringValue(HKCU, 'SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\' + WebView2ClientId, 'pv', Version) or
    RegQueryStringValue(HKCU, 'SOFTWARE\Microsoft\EdgeUpdate\Clients\' + WebView2ClientId, 'pv', Version);
end;

function InitializeSetup(): Boolean;
var
  ErrorCode: Integer;
begin
  Result := True;
  if not IsWebView2RuntimeInstalled then
  begin
    if MsgBox('Kantoku GUI requires the Microsoft Edge WebView2 Runtime, which is not installed.' + #13#10 +
              'The command-line version (kantoku-cli) will still work without it.' + #13#10#13#10 +
              'Open the WebView2 download page now?',
              mbConfirmation, MB_YESNO) = IDYES then
      ShellExec('open', 'https://go.microsoft.com/fwlink/p/?LinkId=2124703',
                '', '', SW_SHOWNORMAL, ewNoWait, ErrorCode);
  end;
end;
