# Install one Microsoft Store package, start it, update it in place to another one and start that.
# For disposable machines only (.github/workflows/store-check.yml): it trusts a throwaway
# certificate machine-wide and signs the downloaded packages, not the uploaded artifacts.
param(
  [Parameter(Mandatory)] [string] $From,
  [Parameter(Mandatory)] [string] $To,
  [Parameter(Mandatory)] [string] $Out
)
$ErrorActionPreference = 'Stop'
if (-not $env:GITHUB_ACTIONS -or $env:RUNNER_ENVIRONMENT -ne 'github-hosted') {
  throw 'This script trusts a test certificate and runs only on a disposable GitHub-hosted machine.'
}
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$failures = @()

function Get-Package([string] $directory) {
  $packages = @(Get-ChildItem -LiteralPath $directory -Filter '*.msix')
  if ($packages.Count -ne 1) { throw "Expected one .msix in $directory, found $($packages.Count)" }
  $zip = [IO.Compression.ZipFile]::OpenRead($packages[0].FullName)
  $reader = [IO.StreamReader]::new($zip.GetEntry('AppxManifest.xml').Open())
  [xml] $manifest = $reader.ReadToEnd()
  $reader.Dispose(); $zip.Dispose()
  "$((Get-FileHash -LiteralPath $packages[0].FullName).Hash)  $($packages[0].Name)" | Add-Content (Join-Path $Out 'sha256.txt')
  return [pscustomobject]@{ Path = $packages[0].FullName; Identity = $manifest.Package.Identity }
}
$old = Get-Package $From
$new = Get-Package $To
"Updating $($old.Identity.Name) $($old.Identity.Version) to $($new.Identity.Version)"
# Windows only updates in place when these match and the version goes up.
if ($old.Identity.Name -ne $new.Identity.Name -or $old.Identity.Publisher -ne $new.Identity.Publisher) {
  throw 'The two packages have different identities, so the Store would treat them as different apps'
}
if ([version] $new.Identity.Version -le [version] $old.Identity.Version) { throw 'The new package has no higher version' }

$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $new.Identity.Publisher -CertStoreLocation Cert:\CurrentUser\My
$cer = Join-Path $env:RUNNER_TEMP 'test.cer'
Export-Certificate -Cert $cert -FilePath $cer | Out-Null
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPeople | Out-Null
$signtool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.0.*\x64\signtool.exe" | Sort-Object FullName | Select-Object -Last 1
foreach ($package in $old, $new) {
  & $signtool.FullName sign /fd SHA256 /sha1 $cert.Thumbprint $package.Path
  if ($LASTEXITCODE -ne 0) { throw 'signtool failed' }
}

function Get-PackageProcess([string] $root) {
  Get-Process -Name 'chudware*' -ErrorAction SilentlyContinue | Where-Object { ($path = $_.Path) -and $path.StartsWith("$root\") }
}
# Start the installed package and wait until its window, engine and Python worker are up.
function Test-Start($installed, [string] $label) {
  Start-Process "shell:AppsFolder\$($installed.PackageFamilyName)!Chudware"
  $clock = [Diagnostics.Stopwatch]::StartNew()
  $log = Join-Path $data 'Roaming\Chudware\logs\hostd.log'
  do {
    Start-Sleep -Seconds 2
    $running = @(Get-PackageProcess $installed.InstallLocation)
    $missing = @()
    if (-not ($running | Where-Object { $_.Name -eq 'chudware' -and $_.MainWindowHandle -ne 0 })) { $missing += 'window' }
    if (-not ($running | Where-Object Name -EQ 'chudware-hostd')) { $missing += 'daemon' }
    if (-not ($running | Where-Object { $_.Name -eq 'chudware-worker' -and $_.Modules.ModuleName -like 'python3*.dll' })) { $missing += 'Python worker' }
    if (-not (Select-String -LiteralPath $log -Pattern 'engine loaded' -SimpleMatch -ErrorAction SilentlyContinue)) { $missing += 'loaded engine' }
  } until (-not $missing -or $clock.Elapsed.TotalSeconds -gt 300)
  if ($missing) { return "${label}: no $($missing -join ', ') within five minutes" }
  Write-Host "${label}: all parts up after $([math]::Round($clock.Elapsed.TotalSeconds)) s"
  Start-Sleep -Seconds 60
  $names = @(Get-PackageProcess $installed.InstallLocation).Name
  foreach ($name in 'chudware', 'chudware-hostd', 'chudware-worker') {
    if ($names -notcontains $name) { "${label}: $name stopped within a minute" }
  }
}
function Wait-Setup([string] $label, [int] $minutes) {
  $deadline = (Get-Date).AddMinutes($minutes)
  do {
    Start-Sleep -Seconds 5
    $state = $null
    try { $state = (Get-Content -LiteralPath $setup -Raw -ErrorAction Stop | ConvertFrom-Json).state } catch { }
  } until ($state -in 'ready', 'idle' -or (Get-Date) -gt $deadline)
  Write-Host "${label}: setup is $state"
  if ($state -notin 'ready', 'idle') { return "${label}: setup did not finish ($state)" }
}
function Save-State([string] $name) {
  Copy-Item -LiteralPath (Join-Path $data 'Roaming\Chudware\logs') -Destination (Join-Path $Out "logs-$name") -Recurse -ErrorAction SilentlyContinue
  Add-Type -AssemblyName System.Windows.Forms, System.Drawing
  $bounds = [Windows.Forms.Screen]::PrimaryScreen.Bounds
  $image = [Drawing.Bitmap]::new($bounds.Width, $bounds.Height)
  [Drawing.Graphics]::FromImage($image).CopyFromScreen($bounds.Location, [Drawing.Point]::Empty, $bounds.Size)
  $image.Save((Join-Path $Out "$name.png"))
}

Add-AppxPackage -Path $old.Path
$before = Get-AppxPackage $old.Identity.Name
$data = Join-Path $env:LOCALAPPDATA "Packages\$($before.PackageFamilyName)\LocalCache"
$setup = Join-Path $data 'Roaming\Chudware\tools\setup-status.json'
$failures += @(Test-Start $before 'Before the update')
$failures += @(Wait-Setup 'Before the update' 40)
Save-State 'before'
# The old version must have worked, or the update proves nothing.
if ($failures.Count) { throw ($failures -join "`n") }

$marker = Join-Path $data 'Roaming\Chudware\update-check.txt'
Set-Content -LiteralPath $marker -Value 'kept'
$tools = @(Get-ChildItem -LiteralPath (Split-Path $setup) -Directory).Name
# The new version starts a fresh log, so nothing the old one wrote can pass for its own.
Get-PackageProcess $before.InstallLocation | Stop-Process -Force
Start-Sleep -Seconds 5
Rename-Item -LiteralPath (Join-Path $data 'Roaming\Chudware\logs') -NewName 'logs-before-update'

Add-AppxPackage -Path $new.Path -ForceApplicationShutdown
$after = Get-AppxPackage $new.Identity.Name
if ($after.Version -ne $new.Identity.Version) { $failures += "Version $($after.Version) is installed after the update" }
if ($after.PackageFamilyName -ne $before.PackageFamilyName) { $failures += 'The update changed the package family name' }
if ((Get-Content -LiteralPath $marker -ErrorAction SilentlyContinue) -ne 'kept') { $failures += 'The update lost the user data' }
$lost = @($tools | Where-Object { -not (Test-Path (Join-Path (Split-Path $setup) $_)) })
if ($lost) { $failures += "The update lost installed tools: $($lost -join ', ')" }
$failures += @(Test-Start $after 'After the update')
$failures += @(Wait-Setup 'After the update' 40)
Save-State 'after'
$errors = @(Get-ChildItem (Join-Path $data 'Roaming\Chudware\logs') -Recurse -File -ErrorAction SilentlyContinue |
  Select-String -Pattern 'ModuleNotFoundError|ImportError|zipimport' | Select-Object -First 5)
if ($errors) { $failures += "Import errors after the update: $($errors.Line -join ' / ')" }
if ($failures.Count) { throw ($failures -join "`n") }
"$($old.Identity.Version) updates to $($new.Identity.Version) in place, keeps its data and starts."
