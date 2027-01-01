# Builds and tests on Windows with Visual Studio's C++ tools. Used by .github/workflows/ci.yml.
# It goes on after a failure, to tell all that is wrong at once.
$ErrorActionPreference = 'Stop'
$blood = '0.0.30'
$sdl = @{ version = '3.4.22'; sha256 = '8e2abf2c6a0d91593b1cc9af6da5368f916da7fc8defae1bb1921247ba30954b' }
$openh264 = @{ version = '2.6.0'; sha256 = '558544ad358283a7ab2930d69a9ceddf913f4a51ee9bf1bfb9e377322af81a69' }

$deps = Join-Path ([IO.Path]::GetTempPath()) 'blood-rdp-deps'
$null = New-Item -ItemType Directory -Force $deps
function Get-Checked($url, $file, $sha256) {
  $to = Join-Path $deps $file
  Invoke-WebRequest $url -OutFile $to
  if ((Get-FileHash $to -Algorithm SHA256).Hash -ne $sha256) { throw "$file has the wrong checksum" }
  $to
}

# The compiler and the linker find Microsoft's headers and libraries through these variables.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio's C++ tools are missing" }
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
  if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
}

$zip = Get-Checked "https://github.com/libsdl-org/SDL/releases/download/release-$($sdl.version)/SDL3-devel-$($sdl.version)-VC.zip" 'sdl.zip' $sdl.sha256
Expand-Archive $zip $deps -Force
$tar = Get-Checked "https://github.com/cisco/openh264/archive/refs/tags/v$($openh264.version).tar.gz" 'openh264.tar.gz' $openh264.sha256
& "$env:SystemRoot\System32\tar.exe" -xf $tar -C $deps
if ($LASTEXITCODE -ne 0) { throw 'openh264.tar.gz does not unpack' }
$sdlRoot = Join-Path $deps "SDL3-$($sdl.version)"
$env:INCLUDE = "$sdlRoot\include;$deps\openh264-$($openh264.version)\codec\api;$env:INCLUDE"
$env:LIB = "$sdlRoot\lib\x64;$env:LIB"

$install = Get-Checked "https://raw.githubusercontent.com/anomalyco/blood/v$blood/tools/install/install.ps1" 'install.ps1' '65312de2da87419dd4a60c38e50d41441c3e292e21a97235ced05e5b0eee9c50'
& $install -Version $blood
$env:PATH = "$env:LOCALAPPDATA\Programs\Blood\bin;$sdlRoot\lib\x64;$env:PATH"

$failed = @()
function Step([string]$command, [string[]]$arguments) {
  Write-Host "== $command $arguments"
  $global:LASTEXITCODE = 0
  try { & $command @arguments } catch { Write-Host $_; $global:LASTEXITCODE = 1 }
  if ($LASTEXITCODE -ne 0) { $script:failed += "$command $arguments" }
}
$null = New-Item -ItemType Directory -Force out
Copy-Item "$sdlRoot\lib\x64\SDL3.dll" out
# The tests run from a folder of their own and without this PATH. Only a machine that is thrown away gets this.
if ($env:GITHUB_ACTIONS) { Copy-Item out/SDL3.dll "$env:SystemRoot\System32" }
Step blood @('check')
Step blood @('test')
Step blood @('build', 'blood_rdp.main', '-o', 'out/blood-rdp.exe')
Step 'out/blood-rdp.exe' @('--help')
Step blood @('build', 'blood_rdp_server.main', '-o', 'out/blood-rdp-server.exe')
Step 'out/blood-rdp-server.exe' @('--help')
Step blood @('build', 'blood_rdp_manager.main', '-o', 'out/blood-rdp-manager.exe')
Step dotnet @('tool', 'install', '--tool-path', "$deps/wix", 'wix', '--version', '5.0.2')
Step "$deps/wix/wix.exe" @('build', 'share/blood-rdp.wxs', '-d', 'Version=0.1.0', '-d', 'BinDir=out', '-o', 'out/blood-rdp.msi')
# The screen of this machine, shared by the server and seen by the client.
$server = Start-Process (Resolve-Path out/blood-rdp-server.exe) '--port 33890' -PassThru -RedirectStandardError out/server.log
Start-Sleep 3
Step 'out/blood-rdp.exe' @('127.0.0.1', '--port', '33890', '-u', 'x', '--screenshot', 'out/screen.png')
Stop-Process $server -ErrorAction SilentlyContinue
Get-Content out/server.log
Step pwsh @('-NoProfile', '-File', 'ci/windows-interop.ps1')
if ($failed) { Write-Host "failed: $($failed -join ', ')"; exit 1 }
