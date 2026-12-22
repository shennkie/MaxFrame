; MaxFrame Lightweight Installer (Inno Setup 6) — Pure NVIDIA v0.7.1
; Zero telemetry, zero forced autostart, clean uninstaller.

#ifndef MyAppVersion
#define MyAppVersion "0.7.1"
#endif

#define MyAppName "MaxFrame"
#define MyAppExeName "MaxFrame.exe"

[Setup]
AppId={{8F9E7A61-3C12-4A4D-B932-0D88A56E11C0}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
DefaultDirName={localappdata}\Programs\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
AppMutex=Local\MaxFrame_SingleInstance
CloseApplications=yes
RestartApplications=no
OutputDir=..\dist
OutputBaseFilename=MaxFrame-Setup
SetupIconFile=..\src\ui\maxframe.ico
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#MyAppExeName}

[Tasks]
Name: "desktopicon"; Description: "Create a &desktop shortcut"; Flags: unchecked
Name: "startup"; Description: "Launch minimized to system tray at sign-in (optional)"; Flags: unchecked

[Files]
Source: "..\build\MaxFrame.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\maxframe_cli.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon
Name: "{userstartup}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Parameters: "--minimized"; Tasks: startup

[UninstallDelete]
Type: filesandordirs; Name: "{localappdata}\MaxFrame\WebView2"

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "Launch {#MyAppName}"; Flags: nowait postinstall skipifsilent

[Code]
function IsWebView2Installed(): Boolean;
var
  Ver: String;
begin
  Result :=
    RegQueryStringValue(HKLM64, 'SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}', 'pv', Ver) or
    RegQueryStringValue(HKCU, 'Software\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}', 'pv', Ver);
end;

function InitializeSetup(): Boolean;
begin
  Result := True;
  if not IsWebView2Installed() then
  begin
    MsgBox(
      'Microsoft Edge WebView2 Runtime was not detected. MaxFrame can still run in system tray / CLI mode, ' +
      'but please install the Evergreen WebView2 Runtime from Microsoft to open the Studio UI.',
      mbInformation, MB_OK);
  end;
end;
