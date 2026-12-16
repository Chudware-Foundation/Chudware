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
Start-Process "shell:AppsFolder\$($installed.PackageFamilyName)!Chudware"
$wanted = 'chudware', 'chudware-hostd', 'chudware-worker'
$seen = @{}
for ($i = 0; $i -lt 90 -and $seen.Count -lt $wanted.Count; $i++) {
  Start-Sleep -Seconds 2
  foreach ($process in Get-Process -Name $wanted -ErrorAction SilentlyContinue) {
    if ($process.Path -and $process.Path.StartsWith($root)) { $seen[$process.Name] = $process.Path }
  }
}
Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith($root) } |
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
# the files it unpacked.
$data = Join-Path $env:LOCALAPPDATA "Packages\$($installed.PackageFamilyName)\LocalCache"
foreach ($name in 'chudware', 'chudware-hostd') {
  if (-not (Get-Process -Name $name -ErrorAction SilentlyContinue)) { $failures += "$name stopped within a minute" }
}
$engineLog = Join-Path $data 'Roaming\Chudware\logs\hostd.log'
if (-not (Select-String -LiteralPath $engineLog -Pattern 'engine loaded' -SimpleMatch -ErrorAction SilentlyContinue)) {
  $failures += 'The engine log does not say that the engine loaded'
}
$python = Get-Process -Name 'chudware-worker' -ErrorAction SilentlyContinue |
  Where-Object { $_.Path -and -not $_.Path.StartsWith($root) -and $_.Modules.ModuleName -like 'python3*.dll' }
if (-not $python) { $failures += 'No unpacked worker is running with Python loaded' }
Add-Type -Namespace Native -Name Window -MemberDefinition '[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(IntPtr type, string title);'
foreach ($name in $wanted) {
  if ([Native.Window]::FindWindowW([IntPtr]::Zero, "$name.exe - System Error") -ne [IntPtr]::Zero) {
    $failures += "Windows shows a system error for $name.exe"
  }
}

# Nothing may download a helper program or the copilot runtime before the user agrees
# (AGENTS.md, "Releases").
function Find-CopilotRuntime {
  Get-ChildItem -Path $env:LOCALAPPDATA, $env:USERPROFILE\.omp -Recurse -Filter 'omp.exe' -ErrorAction SilentlyContinue
}
$tools = Join-Path $data 'Roaming\Chudware\tools'
$setup = Join-Path $tools 'setup-status.json'
$early = @(Find-CopilotRuntime) + @(Get-ChildItem -LiteralPath $tools -Recurse -File -Force -ErrorAction SilentlyContinue)
if ($early.Count) { $failures += "Downloaded without being asked for: $($early[0].FullName)" }

# This file is what "Set up everything" writes. The running app must then finish by itself.
New-Item -ItemType Directory -Force -Path $tools | Out-Null
New-Item -ItemType File -Force -Path (Join-Path $tools 'setup-agreed') | Out-Null
$deadline = (Get-Date).AddMinutes(75)
do {
  Start-Sleep -Seconds 15
  $state = $null
  try { $state = Get-Content -LiteralPath $setup -Raw -ErrorAction Stop | ConvertFrom-Json } catch { }
} until (($state -and $state.state -in 'ready', 'incomplete', 'idle') -or (Get-Date) -gt $deadline)
if (Test-Path $setup) { Copy-Item -LiteralPath $setup -Destination $Out -Force }
if (-not $state -or $state.state -notin 'ready', 'idle') {
  $failures += "Setup did not finish after the user agreed: $($state | ConvertTo-Json -Compress -Depth 5)"
}
if (-not @(Find-CopilotRuntime).Count) {
  $failures += 'Setup did not install the copilot runtime after the user agreed'
}
Save-Screen 'after-setup'
Get-ChildItem -LiteralPath $data -Recurse -File -ErrorAction SilentlyContinue |
  Select-Object Length, FullName | Format-Table -AutoSize | Out-String -Width 400 | Set-Content (Join-Path $Out 'data-files.txt')
Get-ChildItem -LiteralPath $data -Recurse -File -Include '*.log', '*crash*.txt' -ErrorAction SilentlyContinue |
  ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $Out -Force }
Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith($root) } | Stop-Process -Force
Start-Sleep -Seconds 5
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
