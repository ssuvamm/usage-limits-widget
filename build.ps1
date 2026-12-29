# Compiles UsageWidget.cs into %LOCALAPPDATA%\UsageWidget and starts it.
$ErrorActionPreference = 'Stop'
$framework = "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319"
$folder = "$env:LOCALAPPDATA\UsageWidget"
$exe = "$folder\UsageWidget.exe"

New-Item -ItemType Directory -Force $folder | Out-Null
$running = Get-Process UsageWidget -ErrorAction SilentlyContinue
if ($running) {
    $running | Stop-Process -Force
    $running | Wait-Process
}

& "$framework\csc.exe" /nologo /target:winexe /optimize "/out:$exe" `
    "/lib:$framework\WPF" /r:WindowsBase.dll /r:PresentationCore.dll /r:PresentationFramework.dll `
    /r:System.Xaml.dll /r:System.Web.Extensions.dll /r:System.Windows.Forms.dll /r:System.Drawing.dll `
    "$PSScriptRoot\UsageWidget.cs"
if ($LASTEXITCODE -ne 0) { throw "Build failed." }

Start-Process $exe
"Built and started $exe"
