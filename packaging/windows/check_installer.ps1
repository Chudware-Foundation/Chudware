# Install Chudware the way a person does, then check that setup is finished, that the app and
# its engine work, and that uninstalling removes them (AGENTS.md, "Releases").
# For disposable machines only (.github/workflows/installer-check.yml).
#
# Setup.exe is clicked through its wizard: a silent install leaves the helper programs to the
# app, so it would not show what a person gets. -Silent tests that install, which the in-app
# updater uses. With -UserName it runs as a new standard user.
# -SoftwareGl: the machine has only Windows' own OpenGL 1.1, and the app must draw with the
# Mesa that setup installed (host/src/platform/software_gl.h).
param(
  [Parameter(Mandatory)] [string] $Installer,
  [Parameter(Mandatory)] [string] $Out,
  [string] $UserName = '',
  [switch] $Silent,
  [switch] $SoftwareGl
)
$ErrorActionPreference = 'Stop'
if (-not $env:GITHUB_ACTIONS -or $env:RUNNER_ENVIRONMENT -ne 'github-hosted') {
  throw 'This script installs software and creates a user, and runs only on a disposable GitHub-hosted machine.'
}
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$failures = [Collections.Generic.List[string]]::new()
$isMsi = [IO.Path]::GetExtension($Installer) -eq '.msi'

# A folder the new user can read and write too.
$stage = Join-Path $env:SystemDrive 'installer-check'
New-Item -ItemType Directory -Force -Path $stage | Out-Null
icacls $stage /grant '*S-1-5-32-545:(OI)(CI)M' | Out-Null
Copy-Item -LiteralPath $Installer -Destination $stage
$package = Join-Path $stage (Split-Path $Installer -Leaf)
"$((Get-FileHash -LiteralPath $package).Hash)  $(Split-Path $package -Leaf)" | Tee-Object (Join-Path $Out 'sha256.txt')

$credential = $null
if ($UserName) {
  $password = ConvertTo-SecureString ([guid]::NewGuid().ToString() + 'aA1!') -AsPlainText -Force
  New-LocalUser -Name $UserName -Password $password | Out-Null
  Add-LocalGroupMember -SID 'S-1-5-32-545' -Member $UserName
  $credential = [pscredential]::new("$env:COMPUTERNAME\$UserName", $password)
}

# Only Windows' own folders: the hosted machine has Git, CMake and more on PATH, which would
# hide what a person's computer lacks.
$barePath = "$env:SystemRoot\System32;$env:SystemRoot;$env:SystemRoot\System32\Wbem;$env:SystemRoot\System32\WindowsPowerShell\v1.0"

# Windows starts the new user's processes with this script's variables, so name the user's own.
$ownVariables = @()

# Run a command line as the person who installs, and return its process.
function Start-AsUser([string] $command) {
  $script = Join-Path $stage "$([guid]::NewGuid()).cmd"
  Set-Content -LiteralPath $script -Encoding oem -Value (@(
    '@echo off', "set PATH=$barePath", 'set GALLIUM_DRIVER=llvmpipe') + $ownVariables + @(
    $command, 'exit /b %ERRORLEVEL%'))
  $options = @{
    FilePath = $env:ComSpec; ArgumentList = "/d /c $script"; WorkingDirectory = $stage
    WindowStyle = 'Hidden'; PassThru = $true
  }
  if ($credential) { $options.Credential = $credential; $options.LoadUserProfile = $true }
  $process = Start-Process @options
  $null = $process.Handle  # without it, ExitCode stays empty
  return $process
}
function Wait-Command([string] $command, [int] $minutes) {
  $process = Start-AsUser $command
  if (-not $process.WaitForExit($minutes * 60000)) { throw "Still running after $minutes minutes: $command" }
  return $process.ExitCode
}

if ($UserName) {
  $null = Wait-Command 'exit /b 0' 5  # the first start creates the profile
  $sid = (Get-LocalUser -Name $UserName).SID.Value
  $userProfile = (Get-CimInstance Win32_UserProfile -Filter "SID='$sid'").LocalPath
  $ownVariables = @(
    "set USERNAME=$UserName", "set USERPROFILE=$userProfile", "set HOMEPATH=$($userProfile.Substring(2))"
    "set APPDATA=$userProfile\AppData\Roaming", "set LOCALAPPDATA=$userProfile\AppData\Local"
    # Windows gives a profile with a space a short TEMP, such as C:\Users\TESTUS~1\....
    "for %%I in (`"$userProfile\AppData\Local\Temp`") do set TEMP=%%~sI", 'set TMP=%TEMP%')
}
$environmentFile = Join-Path $stage 'environment.txt'
$null = Wait-Command "set > $environmentFile" 5
$person = @{}
foreach ($line in Get-Content -LiteralPath $environmentFile) {
  $name, $value = $line -split '=', 2
  $person[$name] = $value
}
"Installing as $($person.USERNAME), profile $($person.USERPROFILE)"
if ($UserName -and -not $person.USERPROFILE.EndsWith("\$UserName")) {
  throw "The test user has the profile $($person.USERPROFILE)"
}
$appDir = if ($isMsi) { Join-Path $env:ProgramFiles 'Chudware' } else { Join-Path $person.LOCALAPPDATA 'Programs\Chudware' }
$data = Join-Path $person.APPDATA 'Chudware'

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
function Save-Screen([string] $name) {
  $bounds = [Windows.Forms.Screen]::PrimaryScreen.Bounds
  $image = [Drawing.Bitmap]::new($bounds.Width, $bounds.Height)
  [Drawing.Graphics]::FromImage($image).CopyFromScreen($bounds.Location, [Drawing.Point]::Empty, $bounds.Size)
  $image.Save((Join-Path $Out "$name.png"))
}

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public static class Desktop {
  delegate bool Visit(IntPtr window, IntPtr data);
  [DllImport("user32.dll")] static extern bool EnumWindows(Visit visit, IntPtr data);
  [DllImport("user32.dll")] static extern bool EnumChildWindows(IntPtr parent, Visit visit, IntPtr data);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
  [DllImport("user32.dll")] static extern bool IsWindowEnabled(IntPtr window);
  [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr window, uint message, IntPtr w, IntPtr l);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)]
  static extern IntPtr SendMessageTimeoutW(IntPtr window, uint message, IntPtr w, StringBuilder l, uint flags, uint ms, out IntPtr result);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassNameW(IntPtr window, StringBuilder name, int size);
  static string Text(IntPtr window) {
    var text = new StringBuilder(512);
    IntPtr result;
    SendMessageTimeoutW(window, 0x000D /* WM_GETTEXT */, (IntPtr)text.Capacity, text, 2, 2000, out result);
    return text.ToString();
  }
  public static List<string> Titles() {
    var titles = new List<string>();
    EnumWindows((w, d) => { if (IsWindowVisible(w)) titles.Add(Text(w)); return true; }, IntPtr.Zero);
    return titles;
  }
  // The buttons a person can press now in the installer's wizard, by caption.
  public static Dictionary<string, IntPtr> WizardButtons() {
    var buttons = new Dictionary<string, IntPtr>();
    EnumWindows((w, d) => {
      var name = new StringBuilder(64);
      GetClassNameW(w, name, name.Capacity);
      if (name.ToString() != "TWizardForm" || !IsWindowVisible(w)) return true;
      EnumChildWindows(w, (child, e) => {
        if (IsWindowVisible(child) && IsWindowEnabled(child)) buttons[Text(child).Replace("&", "")] = child;
        return true;
      }, IntPtr.Zero);
      return true;
    }, IntPtr.Zero);
    return buttons;
  }
  public static void Press(IntPtr button) { PostMessageW(button, 0x00F5 /* BM_CLICK */, IntPtr.Zero, IntPtr.Zero); }
}
'@

# Chudware keeps parts of its data folder for its user alone, so that user copies what is read here.
$copies = Join-Path $stage 'data'
function Copy-Data {
  $null = Wait-Command "robocopy `"$data`" `"$copies`" setup-status.json .chudware-tool.json *.log /S /XD .downloads /R:2 /W:1 /NP" 10
}

function Test-Copilot {
  $found = Join-Path $stage 'omp.txt'
  $null = Wait-Command "where /r `"$($person.LOCALAPPDATA)`" omp.exe > `"$found`"" 10
  if (-not (Get-Content -LiteralPath $found)) {
    $failures.Add('The copilot runtime is missing after the install')
  }
}

# Everything must be in place when the installer says it is done, before the app ever ran.
function Test-SetupFinished {
  Copy-Data
  $tools = Join-Path $copies 'tools'
  $status = Join-Path $tools 'setup-status.json'
  $state = $null
  if (Test-Path -LiteralPath $status) {
    Copy-Item -LiteralPath $status -Destination $Out -Force
    $state = Get-Content -LiteralPath $status -Raw | ConvertFrom-Json
  }
  if (-not $state -or $state.state -notin 'ready', 'idle') {
    $failures.Add("The installer finished before setup did: $($state | ConvertTo-Json -Compress -Depth 5)")
  }
  $lock = Join-Path $appDir 'assets\tools.lock.json'
  if (-not (Test-Path -LiteralPath $lock)) {
    $failures.Add('The installed app has no list of helper programs')
  } else {
    # Windows Installer gives its actions the machine's PATH, not the caller's.
    $searched = if ($isMsi) { [Environment]::GetEnvironmentVariable('PATH', 'Machine') } else { $barePath }
    $report = foreach ($tool in (Get-Content -LiteralPath $lock -Raw | ConvertFrom-Json).tools) {
      if ($tool.platform -ne 'windows-x86_64') { continue }
      $marker = Join-Path $tools "$($tool.name)\.chudware-tool.json"
      $found = if ((Test-Path -LiteralPath $marker) -and (Get-Content -LiteralPath $marker -Raw | ConvertFrom-Json).sha256 -eq $tool.sha256) {
        'set up'
      } else {
        $places = @($tool.installed_at | Where-Object { $_ }) +
          @(foreach ($command in $tool.commands) { foreach ($folder in $searched -split ';' -ne '') { "$folder\$command.exe" } })
        if ($places | Where-Object {
            Test-Path -Path ([Environment]::ExpandEnvironmentVariables($_.Replace('%LOCALAPPDATA%', $person.LOCALAPPDATA))) }) { 'already on this computer' } else { 'MISSING' }
      }
      if ($found -eq 'MISSING') { $failures.Add("$($tool.title) is missing after the install") }
      "$found`t$($tool.title)"
    }
    $report | Tee-Object (Join-Path $Out 'helper-programs.txt') | Out-Host
  }
  Test-Copilot
}

$log = Join-Path $stage 'install.log'
$app = Join-Path $appDir 'chudware.exe'
$started = Get-Date
if ($isMsi) {
  $code = Wait-Command "msiexec /i `"$package`" /qn /norestart /l*v `"$log`"" 90
  if ($code -notin 0, 3010) { $failures.Add("The MSI stopped with code $code") }
  Test-SetupFinished
  $null = Start-AsUser "start `"`" `"$app`""
} elseif ($Silent) {
  $code = Wait-Command "`"$package`" /VERYSILENT /NORESTART /LOG=`"$log`"" 30
  if ($code -ne 0) { $failures.Add("Setup.exe stopped with code $code") }
  Test-Copilot
  $null = Start-AsUser "start `"`" `"$app`""
} else {
  $setup = Start-AsUser "`"$package`" /LOG=`"$log`""
  $pressed = ''
  while (-not $setup.WaitForExit(2000)) {
    if ((Get-Date) -gt $started.AddMinutes(90)) { Save-Screen 'stuck'; throw 'The installer did not finish in 90 minutes' }
    $buttons = [Desktop]::WizardButtons()
    if ($buttons.ContainsKey('I accept the agreement')) { [Desktop]::Press($buttons['I accept the agreement']) }
    $next = 'Finish', 'Install', 'Next' | Where-Object { $buttons.ContainsKey($_) } | Select-Object -First 1
    if (-not $next) { continue }
    if ($next -ne $pressed) { Save-Screen "wizard-$next" }
    if ($next -eq 'Finish' -and $pressed -ne 'Finish') { Test-SetupFinished }
    [Desktop]::Press($buttons[$next])  # Finish also starts the app, as its ticked box says
    $pressed = $next
  }
  if ($setup.ExitCode -ne 0) { $failures.Add("Setup.exe stopped with code $($setup.ExitCode)") }
  if ($pressed -ne 'Finish') { $failures.Add("The wizard never reached its last page; the last button was '$pressed'") }
}
"The install took $([int]((Get-Date) - $started).TotalMinutes) minutes"

# The app, the engine and the worker must start from the installed files and stay up.
$wanted = 'chudware', 'chudware-hostd', 'chudware-worker'
# Path is read once: a process that exits between two reads has none the second time.
function Get-Installed {
  Get-Process | Where-Object { ($path = $_.Path) -and $path.StartsWith("$appDir\", [StringComparison]::OrdinalIgnoreCase) }
}
for ($i = 0; $i -lt 90; $i++) {
  Start-Sleep -Seconds 2
  $running = @(Get-Installed | ForEach-Object Name)
  if (-not ($wanted | Where-Object { $_ -notin $running })) { break }
}
Start-Sleep -Seconds 60
Save-Screen 'app'
$running = @(Get-Installed | ForEach-Object Name)
foreach ($name in $wanted) { if ($name -notin $running) { $failures.Add("$name is not running a minute after the start") } }
if ($SoftwareGl) {
  $mesa = Get-Installed | Where-Object Name -eq 'chudware' | ForEach-Object { $_.Modules } |
    Where-Object { $_.FileName -like '*\Chudware\tools\mesa\opengl32.dll' }
  if (-not $mesa) { $failures.Add("The app does not draw with setup's Mesa on a computer without OpenGL 3.3") }
}
Copy-Data
$engineLog = Join-Path $copies 'logs\hostd.log'
if (-not (Select-String -LiteralPath $engineLog -Pattern 'engine loaded' -SimpleMatch -ErrorAction SilentlyContinue)) {
  $failures.Add('The engine log does not say that the engine loaded')
}
[Desktop]::Titles() | Where-Object { $_ -like '*System Error*' } | ForEach-Object { $failures.Add("Windows shows: $_") }
if ($Silent) {
  # The app takes over the helper programs. That it started is enough here; the other cases
  # install them all.
  $status = Join-Path $copies 'tools\setup-status.json'
  for ($i = 0; $i -lt 60 -and -not (Test-Path -LiteralPath $status); $i++) { Start-Sleep -Seconds 5; Copy-Data }
  if (-not (Test-Path -LiteralPath $status)) { $failures.Add('The app did not start setting up the helper programs') }
  else { Copy-Item -LiteralPath $status -Destination $Out -Force }
}
Get-Installed | Stop-Process -Force
Start-Sleep -Seconds 5

# Build a part, run a flow solver and more through the installed programs, as the same person.
# Then start the copilot again and again, with a chat every time.
$smokeLogs = foreach ($name in 'smoke_sidecars', 'smoke_copilot') {
  $smoke = Join-Path $stage "$name.py"
  Copy-Item -LiteralPath (Join-Path $PSScriptRoot "..\$name.py") -Destination $smoke
  $smokeLog = Join-Path $stage "$name.txt"
  $code = Wait-Command "`"$((Get-Command python).Source)`" `"$smoke`" --payload `"$appDir`" > `"$smokeLog`" 2>&1" 30
  Get-Content -LiteralPath $smokeLog | Out-Host
  if ($code -ne 0) { $failures.Add("The installed programs failed $name.py (code $code)") }
  $smokeLog
}

Get-Installed | Stop-Process -Force
if ($isMsi) { $code = Wait-Command "msiexec /x `"$package`" /qn /norestart" 15 }
else { $code = Wait-Command "`"$appDir\unins000.exe`" /VERYSILENT /NORESTART" 15 }
if ($code -notin 0, 3010) { $failures.Add("Uninstalling stopped with code $code") }
for ($i = 0; $i -lt 60 -and (Test-Path -LiteralPath $app); $i++) { Start-Sleep -Seconds 2 }
if (Test-Path -LiteralPath $app) { $failures.Add('Uninstalling left the app behind') }

foreach ($file in @($log, $environmentFile, $engineLog) + $smokeLogs) {
  if (Test-Path -LiteralPath $file) { Copy-Item -LiteralPath $file -Destination $Out -Force }
}
if ($failures.Count) { throw ($failures -join "`n") }
'Chudware installs with setup finished, starts, works and uninstalls.'
