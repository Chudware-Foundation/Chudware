# Install and start the Microsoft Store package, then run the Windows App Certification Kit.
# For disposable machines only (.github/workflows/store-check.yml): it trusts a throwaway
# certificate machine-wide. The original package is never modified, only a signed copy.
param(
  [Parameter(Mandatory)] [string] $Directory,
  [Parameter(Mandatory)] [string] $Out
)
$ErrorActionPreference = 'Stop'
if (-not $env:GITHUB_ACTIONS -or $env:RUNNER_ENVIRONMENT -ne 'github-hosted') {
  throw 'This script trusts a test certificate and runs only on a disposable GitHub-hosted machine.'
}
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$packages = @(Get-ChildItem -LiteralPath $Directory -Filter '*.msix')
if ($packages.Count -ne 1) { throw "Expected one .msix in $Directory, found $($packages.Count)" }
"$((Get-FileHash -LiteralPath $packages[0].FullName).Hash)  $($packages[0].Name)" | Tee-Object (Join-Path $Out 'sha256.txt')

$zip = [IO.Compression.ZipFile]::OpenRead($packages[0].FullName)
$reader = [IO.StreamReader]::new($zip.GetEntry('AppxManifest.xml').Open())
[xml] $manifest = $reader.ReadToEnd()
$reader.Dispose(); $zip.Dispose()
$identity = $manifest.Package.Identity

$signed = Join-Path $env:RUNNER_TEMP 'signed.msix'
Copy-Item -LiteralPath $packages[0].FullName -Destination $signed
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $identity.Publisher -CertStoreLocation Cert:\CurrentUser\My
$cer = Join-Path $env:RUNNER_TEMP 'test.cer'
Export-Certificate -Cert $cert -FilePath $cer | Out-Null
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPeople | Out-Null
$kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10'
$signtool = Get-ChildItem "$kits\bin\10.0.*\x64\signtool.exe" | Sort-Object FullName | Select-Object -Last 1
& $signtool.FullName sign /fd SHA256 /sha1 $cert.Thumbprint $signed
if ($LASTEXITCODE -ne 0) { throw 'signtool failed' }

$failures = @()
Add-AppxPackage -Path $signed
$installed = Get-AppxPackage $identity.Name
if (-not $installed) { throw 'The package did not install' }
$root = $installed.InstallLocation
# Read a process's path once: it is null again if the process exits in between (setup's
# helper programs come and go), and a second read would then throw.
function Test-PackageProcess($process) {
  $path = $process.Path
  return [bool]($path -and $path.StartsWith($root))
}

# Measurements for the release tracker: how long until the window appears on the first and on a
# later start, how long first-start setup takes, what it downloads and how much disk it uses.
# A shell-started package gets its environment from the user's, so the startup trace is turned
# on there (with a settings broadcast) and written to a file, as the package has no stderr.
$measure = [ordered]@{}
Add-Type -Namespace Native -Name Env -MemberDefinition '[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr SendMessageTimeoutW(IntPtr hWnd, uint msg, UIntPtr wParam, string lParam, uint flags, uint timeout, out UIntPtr result);'
function Set-StartupTrace([string] $path) {
  [Environment]::SetEnvironmentVariable('CHUDWARE_STARTUP_TRACE', $path, 'User')
  $result = [UIntPtr]::Zero
  [Native.Env]::SendMessageTimeoutW([IntPtr] 0xffff, 0x1A, [UIntPtr]::Zero, 'Environment', 2, 5000, [ref] $result) | Out-Null
}
function Get-ReceivedBytes {
  [long] (Get-NetAdapterStatistics -ErrorAction SilentlyContinue | Measure-Object -Property ReceivedBytes -Sum).Sum
}
function Start-Package([string] $trace) {
  Set-StartupTrace $trace
  $clock = [Diagnostics.Stopwatch]::StartNew()
  Start-Process "shell:AppsFolder\$($installed.PackageFamilyName)!Chudware"
  while ($clock.Elapsed.TotalSeconds -lt 180) {
    $window = Get-Process -Name 'chudware' -ErrorAction SilentlyContinue |
      Where-Object { (Test-PackageProcess $_) -and $_.MainWindowHandle -ne 0 }
    if ($window) { return [math]::Round($clock.Elapsed.TotalSeconds, 2) }
    Start-Sleep -Milliseconds 250
  }
  return $null
}
# Seconds from the window until the three workers of this start answer requests, or $null. hostd
# starts a new worker-stderr.log at every start, and each worker writes one line to it.
function Wait-Worker([datetime] $since) {
  $log = Join-Path $env:LOCALAPPDATA "Packages\$($installed.PackageFamilyName)\LocalCache\Roaming\Chudware\logs\worker-stderr.log"
  $clock = [Diagnostics.Stopwatch]::StartNew()
  while ($clock.Elapsed.TotalSeconds -lt 180) {
    $file = Get-Item -LiteralPath $log -ErrorAction SilentlyContinue
    if ($file -and $file.LastWriteTime -gt $since -and
        @(Select-String -LiteralPath $log -Pattern 'worker ready' -SimpleMatch -ErrorAction SilentlyContinue).Count -ge 3) {
      return [math]::Round($clock.Elapsed.TotalSeconds, 2)
    }
    Start-Sleep -Milliseconds 100
  }
  return $null
}
$receivedBefore = Get-ReceivedBytes
$startedAt = Get-Date
$setupClock = [Diagnostics.Stopwatch]::StartNew()
$measure.first_start_window_s = Start-Package (Join-Path $Out 'startup-trace-first.txt')
if ($null -eq $measure.first_start_window_s) { $failures += 'The first start showed no window within three minutes' }
$measure.first_start_worker_ready_s = Wait-Worker $startedAt
$wanted = 'chudware', 'chudware-hostd', 'chudware-worker'
$seen = @{}
for ($i = 0; $i -lt 90 -and $seen.Count -lt $wanted.Count; $i++) {
  Start-Sleep -Seconds 2
  foreach ($process in Get-Process -Name $wanted -ErrorAction SilentlyContinue) {
    $path = $process.Path
    if ($path -and $path.StartsWith($root)) { $seen[$process.Name] = $path }
  }
}
Get-Process | Where-Object { (Test-PackageProcess $_) } |
  Select-Object Name, Id, MainWindowTitle, Responding, Path | Format-List | Out-String |
  Tee-Object (Join-Path $Out 'processes.txt')
foreach ($name in $wanted) { if (-not $seen[$name]) { $failures += "$name never started from the package" } }

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
function Save-Screen([string] $name) {
  $bounds = [Windows.Forms.Screen]::PrimaryScreen.Bounds
  $image = [Drawing.Bitmap]::new($bounds.Width, $bounds.Height)
  [Drawing.Graphics]::FromImage($image).CopyFromScreen($bounds.Location, [Drawing.Point]::Empty, $bounds.Size)
  $image.Save((Join-Path $Out "$name.png"))
}
Save-Screen 'started'
Start-Sleep -Seconds 60
Save-Screen 'one-minute-later'

# Starting is not enough: the engine must stay up, and the worker must have loaded Python from
# its folder in the package.
$data = Join-Path $env:LOCALAPPDATA "Packages\$($installed.PackageFamilyName)\LocalCache"
# Copy every log and crash note under the package data into $Out\<name>, keeping relative paths so
# same-named logs (hostd*.log, worker logs) from different folders do not overwrite each other.
function Save-Logs([string] $name) {
  $prefix = (Resolve-Path -LiteralPath $data).Path.TrimEnd('\') + '\'
  Get-ChildItem -LiteralPath $data -Recurse -File -Include '*.log', '*.log.1', '*crash*.txt' -ErrorAction SilentlyContinue |
    ForEach-Object {
      $target = Join-Path (Join-Path $Out $name) $_.FullName.Substring($prefix.Length)
      New-Item -ItemType Directory -Force -Path (Split-Path $target) | Out-Null
      Copy-Item -LiteralPath $_.FullName -Destination $target -Force -ErrorAction SilentlyContinue
    }
}
foreach ($name in 'chudware', 'chudware-hostd') {
  if (-not (Get-Process -Name $name -ErrorAction SilentlyContinue)) { $failures += "$name stopped within a minute" }
}
$engineLog = Join-Path $data 'Roaming\Chudware\logs\hostd.log'
if (-not (Select-String -LiteralPath $engineLog -Pattern 'engine loaded' -SimpleMatch -ErrorAction SilentlyContinue)) {
  $failures += 'The engine log does not say that the engine loaded'
}
$python = Get-Process -Name 'chudware-worker' -ErrorAction SilentlyContinue |
  Where-Object { ($path = $_.Path) -and $path.StartsWith((Join-Path $root 'Chudware\sidecars\'), [StringComparison]::OrdinalIgnoreCase) -and
                 $_.Modules.ModuleName -like 'python3*.dll' }
if (-not $python) { $failures += 'No worker is running from the package with Python loaded' }
Add-Type -Namespace Native -Name Window -MemberDefinition '[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(IntPtr type, string title);'
foreach ($name in $wanted) {
  if ([Native.Window]::FindWindowW([IntPtr]::Zero, "$name.exe - System Error") -ne [IntPtr]::Zero) {
    $failures += "Windows shows a system error for $name.exe"
  }
}

# A Store package cannot run anything while it installs, so the first start must set up the
# copilot runtime and every helper program by itself (AGENTS.md, "Releases").
$setup = Join-Path $data 'Roaming\Chudware\tools\setup-status.json'
$deadline = (Get-Date).AddMinutes(75)
# Setup rewrites the status file as it downloads and unpacks. Twenty minutes without a change
# means it is stuck, so stop waiting then instead of at the deadline.
$lastUpdate = $null
$lastChange = Get-Date
do {
  Start-Sleep -Seconds 5
  $state = $null
  try { $state = Get-Content -LiteralPath $setup -Raw -ErrorAction Stop | ConvertFrom-Json } catch { }
  $update = if ($state) { "$($state.state) $($state.number) $($state.received) $($state.updated)" } else { $null }
  if ($update -ne $lastUpdate) { $lastUpdate = $update; $lastChange = Get-Date }
  $stalled = ((Get-Date) - $lastChange).TotalMinutes -gt 20
} until (($state -and $state.state -in 'ready', 'incomplete', 'idle') -or $stalled -or (Get-Date) -gt $deadline)
$measure.first_start_setup_stalled = $stalled
$measure.first_start_setup_s = [math]::Round($setupClock.Elapsed.TotalSeconds)
$measure.first_start_setup_state = if ($state) { $state.state } else { 'missing' }
$measure.first_start_download_mb = [math]::Round(((Get-ReceivedBytes) - $receivedBefore) / 1MB)
if (Test-Path $setup) { Copy-Item -LiteralPath $setup -Destination $Out -Force }
# Setup writes every thread's stack here when it has not finished after ten minutes.
$stacks = Join-Path (Split-Path $setup) 'setup-stacks.txt'
if (Test-Path $stacks) { Copy-Item -LiteralPath $stacks -Destination $Out -Force }
if (-not $state -or $state.state -notin 'ready', 'idle') {
  $failures += "The first start did not finish setup: $($state | ConvertTo-Json -Compress -Depth 5)"
}
if (-not @(Get-ChildItem -Path $env:LOCALAPPDATA, $env:USERPROFILE\.omp -Recurse -Filter 'omp.exe' -ErrorAction SilentlyContinue).Count) {
  $failures += 'The first start did not install the copilot runtime'
}
Save-Screen 'after-setup'
$measure.data_disk_mb = [math]::Round((Get-ChildItem -LiteralPath $data -Recurse -File -Force -ErrorAction SilentlyContinue |
  Measure-Object -Property Length -Sum).Sum / 1MB)
$measure.copilot_runtime_disk_mb = [math]::Round((Get-ChildItem -LiteralPath "$env:USERPROFILE\.omp" -Recurse -File -Force -ErrorAction SilentlyContinue |
  Measure-Object -Property Length -Sum).Sum / 1MB)

Save-Logs 'logs-first-start'
# A later start: everything from the package stopped, then started again with setup done.
Get-Process | Where-Object { (Test-PackageProcess $_) } | Stop-Process -Force
Start-Sleep -Seconds 5
$startedAt = Get-Date
$measure.later_start_window_s = Start-Package (Join-Path $Out 'startup-trace-later.txt')
if ($null -eq $measure.later_start_window_s) { $failures += 'A later start showed no window within three minutes' }
# The daemon on a later start: seconds from the window until a packaged hostd runs (null if none
# within two minutes), and its log as it stands then.
$hostdClock = [Diagnostics.Stopwatch]::StartNew()
$measure.later_start_hostd_s = $null
while ($hostdClock.Elapsed.TotalSeconds -lt 120) {
  if (Get-Process -Name 'chudware-hostd' -ErrorAction SilentlyContinue | Where-Object { Test-PackageProcess $_ }) {
    $measure.later_start_hostd_s = [math]::Round($hostdClock.Elapsed.TotalSeconds, 2)
    break
  }
  Start-Sleep -Milliseconds 250
}
if ($null -eq $measure.later_start_hostd_s) { $failures += 'A later start ran no daemon within two minutes' }
$measure.later_start_worker_ready_s = Wait-Worker $startedAt
if ($null -eq $measure.later_start_worker_ready_s) { $failures += 'The workers were not all ready within three minutes of a later start' }
# Long enough for the worker and the starter part (both came at +134 s and +202 s on store.2).
Start-Sleep -Seconds 180
Save-Logs 'logs-later-start'
Get-CimInstance Win32_Process -Filter "Name LIKE 'chudware%'" |
  Select-Object Name, ProcessId, ParentProcessId, CreationDate, CommandLine | Format-List | Out-String -Width 400 |
  Set-Content (Join-Path $Out 'processes-later-cim.txt')
Get-Process | Where-Object { Test-PackageProcess $_ } |
  Select-Object Name, Id, Responding, StartTime | Format-Table -AutoSize | Out-String |
  Set-Content (Join-Path $Out 'processes-later.txt')
Save-Screen 'later-start'
[Environment]::SetEnvironmentVariable('CHUDWARE_STARTUP_TRACE', $null, 'User')
$measure | ConvertTo-Json | Tee-Object (Join-Path $Out 'measurements.json')
if ($env:GITHUB_STEP_SUMMARY) {
  @('### Store package measurements', '', '| Measurement | Value |', '| --- | --- |') +
    @($measure.GetEnumerator() | ForEach-Object { "| $($_.Key) | $($_.Value) |" }) +
    @('', 'Startup traces (ms since main):', '```') +
    @(Get-Content -Path (Join-Path $Out 'startup-trace-*.txt') -ErrorAction SilentlyContinue) + @('```') |
    Add-Content -Path $env:GITHUB_STEP_SUMMARY
}
Get-ChildItem -LiteralPath $data -Recurse -File -ErrorAction SilentlyContinue |
  Select-Object Length, FullName | Format-Table -AutoSize | Out-String -Width 400 | Set-Content (Join-Path $Out 'data-files.txt')
Get-ChildItem -LiteralPath $data -Recurse -File -Include '*.log', '*.log.1', '*crash*.txt' -ErrorAction SilentlyContinue |
  ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $Out -Force }
Get-Process | Where-Object { (Test-PackageProcess $_) } | Stop-Process -Force
Start-Sleep -Seconds 5

# Start the copilot again and again, with a chat every time. Windows does not let a program
# outside the package start one inside it, so this runs a copy of the packaged files.
$copy = Join-Path $env:TEMP 'chudware-store-copy'
Copy-Item -LiteralPath (Join-Path $root 'Chudware') -Destination $copy -Recurse
& (Get-Command python).Source (Join-Path $PSScriptRoot '..\smoke_copilot.py') --payload $copy 2>&1 |
  Tee-Object (Join-Path $Out 'smoke_copilot.txt') | Out-Host
if ($LASTEXITCODE -ne 0) { $failures += 'The packaged copilot did not finish a chat at every start' }
Remove-Item -LiteralPath $copy -Recurse -Force -ErrorAction SilentlyContinue
Remove-AppxPackage $installed.PackageFullName
if (Get-AppxPackage $identity.Name) { $failures += 'The package did not uninstall' }

$appcert = Join-Path $kits 'App Certification Kit\appcert.exe'
if (-not (Test-Path -LiteralPath $appcert)) {
  $failures += 'The Windows App Certification Kit is not on this machine, so it did not run'
} else {
  $report = Join-Path $Out 'wack.xml'
  & $appcert reset | Out-Null
  & $appcert test -appxpackagepath $signed -reportoutputpath $report
  if (-not (Test-Path -LiteralPath $report)) { $failures += 'The certification kit wrote no report' }
  else {
    [xml] $wack = Get-Content -Raw -LiteralPath $report
    "Certification kit: $($wack.REPORT.OVERALL_RESULT)"
    foreach ($test in $wack.SelectNodes('//TEST')) {
      $result = $test.SelectSingleNode('RESULT').InnerText.Trim()
      if ($result -eq 'PASS') { continue }
      "$result  $($test.NAME)  (optional: $($test.OPTIONAL))"
      $test.SelectNodes('MESSAGES/MESSAGE') | ForEach-Object { "    $($_.TEXT)" }
    }
    if ($wack.REPORT.OVERALL_RESULT -eq 'FAIL') { $failures += 'The certification kit failed the package' }
  }
}
if ($failures.Count) { throw ($failures -join "`n") }
'The package installs, starts, uninstalls and passes the certification kit.'
