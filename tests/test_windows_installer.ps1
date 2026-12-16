param(
    [Parameter(Mandatory)][string]$Installer,
    [Parameter(Mandatory)][string]$Version
)
$ErrorActionPreference = 'Stop'
$Installer = (Resolve-Path -LiteralPath $Installer).Path
$Directory = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Site Audit'
$DesktopLink = Join-Path ([Environment]::GetFolderPath('CommonDesktopDirectory')) 'Site Audit.lnk'
$StartLink = Join-Path ([Environment]::GetFolderPath('CommonPrograms')) 'Site Audit.lnk'
$Entry = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{CEC4D092-F815-46E5-A9F8-66C6D9EB3E8D}_is1'
$Launch = Join-Path $Directory 'Site Audit.exe'
$Runtime = Join-Path $Directory 'Runtime'
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class SiteAuditIcons {
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    public static extern uint ExtractIconEx(string file, int index, IntPtr large, IntPtr small, uint count);
}
'@
function Assert-EmbeddedIcon([string]$Path) {
    $count = [SiteAuditIcons]::ExtractIconEx($Path, -1, [IntPtr]::Zero, [IntPtr]::Zero, 0)
    if ($count -eq 0 -or $count -eq [uint32]::MaxValue) { throw "No embedded icon in $Path." }
}
Assert-EmbeddedIcon $Installer

function Run-Setup([string]$Tasks) {
    $result = Start-Process -FilePath $Installer -ArgumentList @(
        '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', "/TASKS=$Tasks"
    ) -WindowStyle Hidden -Wait -PassThru
    if ($result.ExitCode -ne 0) { throw "Setup exited with code $($result.ExitCode)." }
}

function Assert-Shortcut([string]$Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Missing shortcut $Path." }
    $shell = New-Object -ComObject WScript.Shell
    if ($shell.CreateShortcut($Path).TargetPath -ne $Launch) { throw "Incorrect target for $Path." }
}

if (Test-Path -LiteralPath $Entry) { throw 'The test requires a clean runner.' }
try {
    Run-Setup 'startmenuicon,desktopicon'
    $entryProperties = Get-ItemProperty -LiteralPath $Entry
    if ($entryProperties.DisplayVersion -ne $Version) { throw 'Incorrect all-users install version.' }
    Assert-Shortcut $StartLink
    Assert-Shortcut $DesktopLink
    foreach ($class in @('.siteaudit','site-audit\shell\open\command')) {
        if (!(Test-Path -LiteralPath "HKLM:\SOFTWARE\Classes\$class")) {
            throw "Missing Explorer or browser registration for $class."
        }
    }
    Assert-EmbeddedIcon $Launch
    Assert-EmbeddedIcon (Join-Path $Runtime 'Site Audit Desktop.exe')
    Assert-EmbeddedIcon (Join-Path $Runtime 'Site Audit CLI.exe')
    foreach ($file in @('Site Audit.exe','installed-mode.txt','Runtime\Site Audit Desktop.exe','Runtime\Site Audit CLI.exe',
                        'Runtime\resources.pri','Runtime\Microsoft.WindowsAppRuntime.Bootstrap.dll')) {
        if (!(Test-Path -LiteralPath (Join-Path $Directory $file) -PathType Leaf)) { throw "Missing $file." }
    }
    if ((& (Join-Path $Runtime 'Site Audit CLI.exe') --version) -notmatch '^site-audit \d+\.\d+\.\d+$' -or
        $LASTEXITCODE -ne 0) { throw 'Installed CLI did not run.' }

    # Recreate files left by the old flat installer, then upgrade in place.
    foreach ($name in @('site-audit.exe','site-audit-desktop.exe','resources.pri','axe.min.js')) {
        Set-Content -LiteralPath (Join-Path $Directory $name) -Value 'Old payload'
    }
    Run-Setup 'startmenuicon'
    foreach ($name in @('site-audit.exe','site-audit-desktop.exe','resources.pri','axe.min.js')) {
        if (Test-Path -LiteralPath (Join-Path $Directory $name)) { throw "Legacy file retained: $name" }
    }
    Assert-Shortcut $StartLink
    if (Test-Path -LiteralPath $DesktopLink) { throw 'Deselected desktop shortcut was retained.' }
}
finally {
    if (Test-Path -LiteralPath $Entry) {
        $command = (Get-ItemProperty -LiteralPath $Entry).QuietUninstallString
        $uninstaller = [regex]::Match($command, '^"([^"]+)"').Groups[1].Value
        if (!$uninstaller) { throw 'Quiet uninstall is missing.' }
        $result = Start-Process -FilePath $uninstaller -ArgumentList '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART' -WindowStyle Hidden -Wait -PassThru
        if ($result.ExitCode -ne 0) { throw "Uninstall exited with code $($result.ExitCode)." }
    }
}
foreach ($path in @($Entry, $Launch, $StartLink, $DesktopLink,
                      'HKLM:\SOFTWARE\Classes\.siteaudit','HKLM:\SOFTWARE\Classes\site-audit')) {
    if (Test-Path -LiteralPath $path) { throw "Uninstall left $path." }
}
