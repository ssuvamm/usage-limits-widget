# Compiles widget.cpp into %LOCALAPPDATA%\UsageWidget and starts it. Needs MinGW-w64.
$ErrorActionPreference = 'Stop'
$folder = "$env:LOCALAPPDATA\UsageWidget"
$exe = "$folder\UsageWidget.exe"

if (-not (Get-Command g++ -ErrorAction SilentlyContinue)) {
    throw "g++ was not found. Install it with: winget install BrechtSanders.WinLibs.POSIX.UCRT"
}

New-Item -ItemType Directory -Force $folder | Out-Null
$running = Get-Process UsageWidget -ErrorAction SilentlyContinue
if ($running) {
    $running | Stop-Process -Force
    $running | Wait-Process
}

g++ -std=c++17 -Os -s -Wall -municode -mwindows -static "-DUNICODE" "-D_UNICODE" "-D_WIN32_WINNT=0x0A00" `
    -ffunction-sections -fdata-sections "-Wl,--gc-sections" "$PSScriptRoot\widget.cpp" -o $exe `
    -lgdiplus -lwinhttp -ladvapi32 -lshell32 -lcomctl32 -lgdi32 -luser32
if ($LASTEXITCODE -ne 0) { throw "Build failed." }

Start-Process $exe
"Built and started $exe"
