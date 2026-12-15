param([string] $Destination = "build-windows/winui")
$ErrorActionPreference = 'Stop'
$version = '1.8.251106002'
$root = (New-Item -ItemType Directory -Force $Destination).FullName
$meta = (New-Item -ItemType Directory -Force "$root/meta").FullName
nuget install Microsoft.WindowsAppSDK -Version $version -Source https://api.nuget.org/v3/index.json -OutputDirectory "$root/packages" -ExcludeVersion -NonInteractive -DirectDownload -Verbosity quiet -Framework native
if ($LASTEXITCODE) { throw 'NuGet restore failed' }
Get-ChildItem "$root/packages" -Filter '*.winmd' -Recurse | Where-Object {
    $_.Name -match '^(Microsoft|WindowsAppRuntime)' -and $_.FullName -notmatch '[/\\](tools|samples)[/\\]'
} | Sort-Object FullName | ForEach-Object { Copy-Item $_.FullName $meta -Force }
$bootstrap = Get-ChildItem "$root/packages" -Recurse -Filter 'Microsoft.WindowsAppRuntime.Bootstrap.dll' |
    Where-Object { $_.FullName -match '[/\\](win10-x64|win-x64|x64)[/\\]' } | Select-Object -First 1
if (!$bootstrap) { throw 'Missing x64 bootstrap library' }
Copy-Item $bootstrap.FullName $root -Force
$webViewPackage = "$root/packages/Microsoft.Web.WebView2"
$webViewLoader = "$webViewPackage/build/native/x64/WebView2Loader.dll"
$webViewCore = "$webViewPackage/runtimes/win-x64/native_uap/Microsoft.Web.WebView2.Core.dll"
foreach ($library in @($webViewLoader, $webViewCore)) {
    if (!(Test-Path -LiteralPath $library -PathType Leaf)) { throw "Missing x64 WebView2 component: $library" }
    Copy-Item -LiteralPath $library -Destination $root -Force
}
$tool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*\x64\cppwinrt.exe" |
    Sort-Object FullName -Descending | Select-Object -First 1
if (!$tool) { throw 'Install Windows SDK C++/WinRT tools' }
Get-ChildItem $meta -Name
& $tool.FullName -input $meta -input sdk -output "$root/include"
if ($LASTEXITCODE -or !(Test-Path "$root/include/winrt/Microsoft.UI.Xaml.h")) { throw 'Cannot generate WinUI projections' }
$interop = Get-ChildItem "$root/packages" -Recurse -Filter 'Microsoft.UI.Interop.h' |
    Where-Object { $_.Directory.Name -eq 'winrt' } | Select-Object -First 1
if (!$interop) { throw 'Windows App SDK C++ interop header missing' }
Copy-Item $interop.FullName "$root/include/winrt/Microsoft.UI.Interop.h" -Force
# The unpackaged native host has no XAML compiler to merge the WinUI theme index.
$pri = Get-ChildItem "$root/packages" -Recurse -Filter "*.pri" |
    Where-Object { $_.FullName -match 'Microsoft.WindowsAppSDK.WinUI' -and $_.FullName -notmatch '[/\\](arm64|x86|win-x86|win-arm64)[/\\]' } |
    Sort-Object @{Expression={ $_.Name -eq "Microsoft.UI.Xaml.pri" };Descending=$true}, @{Expression={ $_.Length };Descending=$true} |
    Select-Object -First 1
if (!$pri) {
    Get-ChildItem "$root/packages" -Recurse -Filter "*.pri" | Select-Object -ExpandProperty FullName
    throw "WinUI resource index missing"
}
Write-Host "WinUI resources: $($pri.FullName)"
Copy-Item $pri.FullName "$root/resources.pri" -Force
