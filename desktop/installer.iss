#ifndef AppVersion
  #error AppVersion is required
#endif
#ifndef PayloadDir
  #error PayloadDir is required
#endif

[Setup]
AppId={{CEC4D092-F815-46E5-A9F8-66C6D9EB3E8D}
AppName=Site Audit
AppVersion={#AppVersion}
AppPublisher=Lanntern
AppPublisherURL=https://github.com/Lanntern/sitemap-validator
AppUpdatesURL=https://github.com/Lanntern/sitemap-validator/releases/latest
DefaultDirName={autopf}\Site Audit
DisableDirPage=no
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
MinVersion=10.0.17763
OutputBaseFilename=Site-Audit-Windows-x64-Setup
SetupIconFile=site-audit.ico
UninstallDisplayIcon={app}\Site Audit.exe
UninstallFilesDir={app}\Uninstall
ChangesAssociations=yes
Compression=lzma2
SolidCompression=yes

[Tasks]
Name: "startmenuicon"; Description: "Create a Start menu shortcut"
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "{#PayloadDir}\Site Audit.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\site-audit-desktop.exe"; DestDir: "{app}\Runtime"; DestName: "Site Audit Desktop.exe"; Flags: ignoreversion
Source: "{#PayloadDir}\site-audit.exe"; DestDir: "{app}\Runtime"; DestName: "Site Audit CLI.exe"; Flags: ignoreversion
Source: "{#PayloadDir}\*"; DestDir: "{app}\Runtime"; Excludes: "Site Audit.exe,site-audit-desktop.exe,site-audit.exe"; Flags: ignoreversion
Source: "installed-mode.txt"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Site Audit"; Filename: "{app}\Site Audit.exe"; WorkingDir: "{app}"; AppUserModelID: "Lanntern.SiteAudit"; Tasks: startmenuicon
Name: "{autodesktop}\Site Audit"; Filename: "{app}\Site Audit.exe"; WorkingDir: "{app}"; AppUserModelID: "Lanntern.SiteAudit"; Tasks: desktopicon

[Registry]
Root: HKLM; Subkey: "Software\Microsoft\Windows\CurrentVersion\App Paths\Site Audit.exe"; ValueType: string; ValueData: "{app}\Site Audit.exe"; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Lanntern\Site Audit"; ValueType: string; ValueName: "InstallDirectory"; ValueData: "{app}"; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Classes\site-audit"; ValueType: string; ValueData: "URL:Site Audit"; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Classes\site-audit"; ValueType: string; ValueName: "URL Protocol"
Root: HKLM; Subkey: "Software\Classes\site-audit\shell\open\command"; ValueType: string; ValueData: """{app}\Site Audit.exe"" --open ""%1"""
Root: HKLM; Subkey: "Software\Classes\.siteaudit"; ValueType: string; ValueData: "Lanntern.SiteAudit.Project"; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Classes\Lanntern.SiteAudit.Project"; ValueType: string; ValueData: "Site Audit Project"; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Classes\Lanntern.SiteAudit.Project\DefaultIcon"; ValueType: string; ValueData: """{app}\Site Audit.exe"",0"
Root: HKLM; Subkey: "Software\Classes\Lanntern.SiteAudit.Project\shell\open\command"; ValueType: string; ValueData: """{app}\Site Audit.exe"" --open ""%1"""

[InstallDelete]
Type: files; Name: "{app}\site-audit.exe"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\site-audit-desktop.exe"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\resources.pri"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\Microsoft.WindowsAppRuntime.Bootstrap.dll"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\axe.min.js"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\axe-SOURCE.txt"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\axe-LICENSE"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\axe-LICENSE-3RD-PARTY.txt"; Check: IsExistingSiteAuditInstall
Type: files; Name: "{app}\disable-updates"; Check: IsLegacyUpdateMarker
Type: files; Name: "{autoprograms}\Site Audit.lnk"; Check: not WizardIsTaskSelected('startmenuicon')
Type: files; Name: "{autodesktop}\Site Audit.lnk"; Check: not WizardIsTaskSelected('desktopicon')

[Run]
Filename: "{app}\Site Audit.exe"; Description: "Launch Site Audit"; Flags: nowait postinstall skipifsilent runasoriginaluser

[Code]
function IsExistingSiteAuditInstall: Boolean;
begin
  Result := FileExists(ExpandConstant('{app}\installed-mode.txt'));
end;

function IsLegacyUpdateMarker: Boolean;
var
  Existing: AnsiString;
begin
  Result := LoadStringFromFile(ExpandConstant('{app}\disable-updates'), Existing)
    and (Pos('This installation is maintained through Windows Setup.', Existing) = 1);
end;
