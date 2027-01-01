# Tries our programs with Microsoft's: our client with the Remote Desktop of this machine, and mstsc with our server.
# It makes a user and opens Remote Desktop, so it only runs on a build machine that is thrown away afterwards.
$ErrorActionPreference = 'Continue'
if (-not $env:GITHUB_ACTIONS) { Write-Host 'only for build machines'; exit 1 }
$out = (Resolve-Path out).Path
$shared = (New-Item -ItemType Directory -Force "$out/interop").FullName
# `net user` asks about passwords of more than 14 characters.
$password = (-join (1..11 | ForEach-Object { [char](Get-Random -Minimum 97 -Maximum 123) })) + 'A1!'
$bad = 0
function Tell($ok, $what) {
  Write-Host "$(if ($ok) { 'ok  ' } else { 'FAIL' }) $what"
  if (-not $ok) { $script:bad++ }
}
function Wait-For([int]$seconds, [scriptblock]$what) {
  $end = (Get-Date).AddSeconds($seconds)
  while ((Get-Date) -lt $end) { if (& $what) { return $true }; Start-Sleep -Milliseconds 500 }
  $false
}
# What this machine's own screen shows, seen through our server and client.
$eye = Start-Process "$out/blood-rdp-server.exe" '--port 33890' -PassThru -WindowStyle Minimized -RedirectStandardError "$out/interop-eye.log"
function Look($name) { & "$out/blood-rdp.exe" 127.0.0.1 --port 33890 -u x --settle-ms 1500 --screenshot "$out/$name.png" }

Write-Host '== Windows and our client'
net user rdptry $password /add | Out-Null
Tell ($LASTEXITCODE -eq 0) 'there is a user to sign in as'
net localgroup 'Remote Desktop Users' rdptry /add | Out-Null
Set-ItemProperty 'HKLM:\System\CurrentControlSet\Control\Terminal Server' fDenyTSConnections 0
$oobe = New-Item -Force 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\OOBE'
Set-ItemProperty $oobe.PSPath DisablePrivacyExperience 1
Set-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System' EnableFirstLogonAnimation 0
Start-Service TermService
# What the new user does as soon as the desktop is there.
$work = (New-Item -ItemType Directory -Force 'C:\rdptry').FullName
@'
if ($env:USERNAME -ne 'rdptry') { exit }
$there = '\\tsclient\try'
$lines = [Collections.Generic.List[string]]::new()
function Check($what, [scriptblock]$do) {
  try { $r = & $do; $lines.Add("$(if ($r) { 'ok  ' } else { 'FAIL' }) $what") } catch { $lines.Add("FAIL $what`: $_") }
}
Add-Type -AssemblyName System.Windows.Forms
$size = [Windows.Forms.Screen]::PrimaryScreen.Bounds
Check "the desktop is $($size.Width)x$($size.Height)" { $size.Width -eq 900 -and $size.Height -eq 600 }
Check 'the shared folder is there' { Test-Path "$there\big.bin" }
Check 'a file of 3 MB arrives whole' { (Test-Path "$there\big.txt") -and (Get-FileHash "$there\big.bin").Hash -eq (Get-Content "$there\big.txt") }
Check 'a file goes back' { Copy-Item "$env:SystemRoot\System32\notepad.exe" "$there\back.bin" -ErrorAction Stop; $true }
Check 'a file gets a new name' { Rename-Item "$there\old.txt" 'new name.txt' -ErrorAction Stop; (Get-Content "$there\new name.txt") -eq 'old' }
Check 'a file gets another time' { (Get-Item "$there\new name.txt").LastWriteTimeUtc = [datetime]'2001-09-09'; (Get-Item "$there\new name.txt").LastWriteTimeUtc -eq [datetime]'2001-09-09' }
Check 'folders are made and deleted' { New-Item -ItemType Directory "$there\made\deep" -ErrorAction Stop; Remove-Item -Recurse "$there\made" -ErrorAction Stop; -not (Test-Path "$there\made") }
Check 'text arrives through the clipboard' { for ($i = 0; $i -lt 40; $i++) { if ((Get-Clipboard) -eq 'from outside') { return $true }; Start-Sleep -Milliseconds 500 }; $false }
Set-Clipboard "from inside $([char]0xFC)"
Check 'sound plays without an error' { (New-Object Media.SoundPlayer "$env:SystemRoot\Media\tada.wav").PlaySync(); $true }
$lines | Set-Content C:\rdptry\result.txt
'@ | Set-Content "$work\try.ps1"
icacls $work /grant 'rdptry:(OI)(CI)M' | Out-Null
'@start /min powershell -NoProfile -ExecutionPolicy Bypass -File C:\rdptry\try.ps1' | Set-Content "$env:ProgramData\Microsoft\Windows\Start Menu\Programs\StartUp\rdptry.cmd"
$bytes = [byte[]]::new(3000000); [Random]::new(7).NextBytes($bytes)
[IO.File]::WriteAllBytes("$shared/big.bin", $bytes)
(Get-FileHash "$shared/big.bin").Hash | Set-Content "$shared/big.txt"
'old' | Set-Content "$shared/old.txt"

$env:BLOOD_RDP_PASSWORD = 'certainly wrong'
& "$out/blood-rdp.exe" 127.0.0.2 -u rdptry --screenshot "$out/interop-wrong.png"
Tell ($LASTEXITCODE -ne 0) 'a wrong password is refused'
$env:BLOOD_RDP_PASSWORD = $password
# A window here learns what was copied when it gets the focus, so this comes first.
Set-Clipboard 'from outside'
$client = Start-Process "$out/blood-rdp.exe" @('127.0.0.2', '-u', 'rdptry', '--size', '900x600', '--drive', "try=$shared") -PassThru -RedirectStandardError "$out/interop-client.log"
Start-Sleep 20
Look 'interop-signing-in'
$done = Wait-For 100 { Test-Path "$work\result.txt" }
Tell $done 'the new user has signed in and tried everything'
if ($done) {
  $told = Get-Content "$work\result.txt"
  $told
  $bad += @($told -like 'FAIL*').Count
}
Tell ((Get-Clipboard) -eq "from inside $([char]0xFC)") 'text comes back through the clipboard'
Tell ((Test-Path "$shared/back.bin") -and (Get-FileHash "$shared/back.bin").Hash -eq (Get-FileHash "$env:SystemRoot\System32\notepad.exe").Hash) 'the file that came back is whole'
Look 'interop-windows'
Tell (-not $client.HasExited) 'the client is still connected'
query session
Get-Content "$out/interop-client.log"
Stop-Process $client -ErrorAction SilentlyContinue
Remove-Item "$shared/*.bin"

Write-Host '== mstsc and our server'
$null = New-Item -Force 'HKCU:\Software\Microsoft\Terminal Server Client'
Set-ItemProperty 'HKCU:\Software\Microsoft\Terminal Server Client' AuthenticationLevelOverride 0 -Type DWord
cmdkey /generic:TERMSRV/127.0.0.2 /user:rdptry /pass:$password | Out-Null
# First a moving test picture, then this screen, in which the window of mstsc shows itself.
foreach ($kind in @{ name = 'picture'; port = 33891; more = '--demo' }, @{ name = 'screen'; port = 33892; more = '' }) {
  $log = "$out/interop-server-$($kind.name).log"
  $server = Start-Process "$out/blood-rdp-server.exe" "$($kind.more) --bind 127.0.0.2 --port $($kind.port) -u rdptry" -PassThru -WindowStyle Minimized -RedirectStandardError $log
  Start-Sleep 1
  $mstsc = Start-Process mstsc "/v:127.0.0.2:$($kind.port) /w:800 /h:600" -PassThru
  $came = Wait-For 20 { (Get-Content $log -Raw) -match 'client rdptry at' }
  Tell $came "mstsc has connected to the $($kind.name)"
  Start-Sleep 6
  Look "interop-mstsc-$($kind.name)"
  Tell ($came -and -not ((Get-Content $log -Raw) -match 'client left')) 'it is still connected'
  Stop-Process $mstsc -ErrorAction SilentlyContinue
  Start-Sleep 2
  Get-Content $log
  Stop-Process $server -ErrorAction SilentlyContinue
}
Stop-Process $eye -ErrorAction SilentlyContinue
cmdkey /delete:TERMSRV/127.0.0.2 | Out-Null
if ($bad) { Write-Host "$bad of these failed"; exit 1 }
exit 0
