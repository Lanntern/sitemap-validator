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
Compression=lzma2
SolidCompression=yes

[Tasks]
Name: "startmenuicon"; Description: "Create a Start menu shortcut"
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "{#PayloadDir}\*"; DestDir: "{app}"; Flags: ignoreversion
Source: "installed-mode.txt"; DestDir: "{app}"; DestName: "disable-updates"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Site Audit"; Filename: "{app}\Site Audit.exe"; WorkingDir: "{app}"; Tasks: startmenuicon
Name: "{autodesktop}\Site Audit"; Filename: "{app}\Site Audit.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[InstallDelete]
Type: files; Name: "{autoprograms}\Site Audit.lnk"; Check: not WizardIsTaskSelected('startmenuicon')
Type: files; Name: "{autodesktop}\Site Audit.lnk"; Check: not WizardIsTaskSelected('desktopicon')

[Run]
Filename: "{app}\Site Audit.exe"; Description: "Launch Site Audit"; Flags: nowait postinstall skipifsilent runasoriginaluser
