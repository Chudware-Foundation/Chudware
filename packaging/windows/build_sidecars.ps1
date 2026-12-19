# Build protected production sidecars into a builder-owned output directory. Configure host and
# hostd with -DCHUDWARE_DEVELOPER_BUILD=OFF first, and generate protected assets under
# host/build-win/generated/protected-assets. Pass outputs via --worker-bin/--mcp-bin
# before hashing the immutable Windows payload. omp itself is not shipped: Chudware uses
# the user's official install (services/agent/omp_runtime.py).
# -Python / CHUDWARE_RELEASE_PYTHON is the release compiler venv interpreter (requirements.txt +
# packaging/requirements-release.txt). When CHUDWARE_WHEELHOUSE names a reviewed offline
# wheelhouse, -BasePython / CHUDWARE_BASE_PYTHON authenticates that venv against it first.
param(
    [Parameter(Mandatory = $true)]
    [string]$OutputDir,
    [string]$Python = $env:CHUDWARE_RELEASE_PYTHON,
    [string]$BasePython = $env:CHUDWARE_BASE_PYTHON,
    [string]$HostBinary = "",
    [string]$HostdBinary = "",
    # Engine library whose advisor closure is carried into the GUI runtime root. Defaults to
    # the first libchudware.dll found beside the host/hostd binaries or in the core build trees.
    [string]$EngineBinary = "",
    # Compile just the sidecars into -OutputDir\sidecars and stop. Needs only the source tree
    # and the release Python, so CI compiles them in their own job while the engine builds;
    # it takes hours on a hosted runner.
    [switch]$CompileOnly,
    # Directory holding the sidecars folder from a -CompileOnly run of this same source tree;
    # it is staged instead of being compiled again.
    [string]$PrebuiltDir = "",
    # Release version stamped into the executables, for example 0.3.0 or 0.3.0-rc.1.
    [string]$Version = "0.0.0"
)

$ErrorActionPreference = "Stop"
$Root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\.."))
$OutputDir = [IO.Path]::GetFullPath($OutputDir)
$Entry = Join-Path $Root "services\compiled_entry.py"
$ReleaseRequirements = Join-Path $Root "packaging\requirements-release.txt"
$ProtectedAssetsOut = Join-Path $Root "host\build-win\generated\protected-assets"
# The sidecars are one standalone folder, <OutputDir>\sidecars, installed as <app>\sidecars:
# chudware-worker.exe and chudware-mcp.exe beside the one Python runtime and set of libraries
# they share. A onefile program unpacked about 1.2 GB into the user's cache and checked every
# file of it on every start, which took a minute per worker, and concurrent starts raced to
# rewrite the same files. The folder keeps their DLLs from colliding with the GUI's.
$SidecarNames = @("chudware-worker", "chudware-mcp")
if (-not $HostBinary) { $HostBinary = Join-Path $Root "host\build-win\bin\chudware.exe" }
if (-not $HostdBinary) { $HostdBinary = Join-Path $Root "build\windows-occt\bin\chudware-hostd.exe" }

if (-not (Test-Path -LiteralPath $Entry -PathType Leaf)) {
    throw "services/compiled_entry.py is required for release sidecars"
}
if (-not (Test-Path -LiteralPath $OutputDir -PathType Container)) {
    New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
}
if (-not $BasePython) { $BasePython = $env:CHUDWARE_CI_BASE_PYTHON }
if (-not $Python) { $Python = Join-Path $Root ".venv\Scripts\python.exe" }
$Python = [IO.Path]::GetFullPath($Python)

function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    $removed = @{}
    foreach ($variable in @(Get-ChildItem Env: | Where-Object {
        $_.Name -match '^(PYTHON|LD_|DYLD_)|^(__PYVENV_LAUNCHER__|VIRTUAL_ENV)$'
    })) {
        $removed[$variable.Name] = $variable.Value
        Remove-Item ("Env:" + $variable.Name)
    }
    try {
        & $Program @Arguments
        $code = $LASTEXITCODE
    } finally {
        foreach ($name in $removed.Keys) { Set-Item ("Env:" + $name) $removed[$name] }
    }
    if ($code -ne 0) { throw "$Program failed with exit code $code" }
}
function Invoke-ReleasePython([string[]]$Arguments) {
    Invoke-Checked $Python (@("-I", "-c",
        "import sys;sys.path.insert(0,sys.argv[1]);from services.installer.provision import run_python_entry;run_python_entry(sys.argv[1],sys.argv[2],sys.argv[3:])",
        $Root, (Join-Path $ProtectedAssetsOut "python")) + $Arguments)
}

if ($env:CHUDWARE_WHEELHOUSE) {
    if (-not $BasePython -or -not [IO.Path]::IsPathRooted($BasePython)) {
        throw "CHUDWARE_BASE_PYTHON must identify a separately authenticated absolute base Python"
    }
    # The trusted base inspects candidate executable/config/platform libraries and
    # complete package bytes before ANY candidate startup, including asset generation.
    $compilerVenv = Split-Path -Parent (Split-Path -Parent $Python)
    Invoke-Checked $BasePython @("-I", "-S", "-c",
        "import sys;sys.path.insert(0,sys.argv[1]);from services.installer.provision import main;sys.exit(main(sys.argv[2:]))",
        $Root, "--check-inputs", "--base-python", $BasePython, "--venv-dir", $compilerVenv, "--wheelhouse", $env:CHUDWARE_WHEELHOUSE)
}


function Assert-ProductionCache([string]$BuildDir, [string]$Label) {
    $resolved = [IO.Path]::GetFullPath($BuildDir)
    $cache = Join-Path $resolved "CMakeCache.txt"
    if (-not (Test-Path -LiteralPath $cache -PathType Leaf)) {
        throw "$Label has no CMakeCache.txt: $cache"
    }
    $matches = @(Select-String -LiteralPath $cache -SimpleMatch "CHUDWARE_DEVELOPER_BUILD:BOOL=OFF")
    if ($matches.Count -ne 1 -or $matches[0].Line -ne "CHUDWARE_DEVELOPER_BUILD:BOOL=OFF") {
        throw "$Label was not explicitly configured with CHUDWARE_DEVELOPER_BUILD=OFF"
    }
}

function Get-VerifiedBinaryBuildDir([string]$Binary, [string]$Label) {
    $resolved = [IO.Path]::GetFullPath($Binary)
    if (-not (Test-Path -LiteralPath $resolved -PathType Leaf)) {
        throw "$Label binary is missing: $resolved"
    }
    $buildDir = [IO.Path]::GetFullPath((Join-Path (Split-Path $resolved -Parent) ".."))
    Assert-ProductionCache $buildDir $Label
    return $buildDir
}

function Generate-ProtectedAssets {
    Write-Host "==> generating protected prompt and role tables"
    Invoke-ReleasePython @(
        (Join-Path $Root "packaging\embed_protected_assets.py"),
        "--source-root", $Root,
        "--output-dir", $ProtectedAssetsOut
    )
    $required = Join-Path $ProtectedAssetsOut "python\chudware_protected_assets.py"
    if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
        throw "protected asset generator did not produce $required"
    }
}

function Build-PythonSidecars {
    Invoke-ReleasePython @("-c", "import nuitka")
    $work = Join-Path $Root "build\release-sidecars\windows"
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $work | Out-Null

    # pycolmap is a bundled runtime package declared in packaging\requirements-release.txt;
    # forcing it makes a release Python without it fail here instead of shipping without it.
    # Both sidecars re-enter compiled_entry as `--module services.sim.job_worker <job_id>`
    # for background simulation jobs (services\sim\jobs.py), and the topology tool/study
    # modules back those jobs; forcing them fails the build if any is missing.
    $includes = @("--include-module=chudware_protected_assets",
                  "--include-module=services.worker_main", "--include-module=services.mcp.server",
                  "--include-package=omp_rpc",
                  "--include-package=pycolmap",
                  "--include-module=services.sim.job_worker",
                  "--include-module=services.sim.topology",
                  "--include-module=services.mcp.topology_tools",
                  "--include-module=services.parts.vendor_parts",
                  "--include-module=services.deliverables.worker_rpc",
                  "--include-module=services.parts.worker_rpc",
                  "--include-module=services.agent.worker_rpc",
                  "--include-module=services.reveng.worker_rpc",
                  "--include-module=services.dag.worker_rpc",
                  "--include-module=services.agent.subagent_rpc",
                  "--include-module=services.plm.worker_rpc",
                  "--include-module=services.sim.em.worker_rpc",
                  "--include-module=services.sim.multiphysics_rpc",
                  "--include-module=services.sim.topology_worker_rpc",
                  "--include-module=services.piping.worker_rpc",
                  "--include-module=services.manufacturing.printers.worker_rpc")

    # Nuitka puts the main script's directory on the import path. Compiling the entry in
    # place would make services\ a root, so services\mcp would shadow the PyPI `mcp` SDK
    # (`from mcp.server.fastmcp import FastMCP` then dies at startup). Compile a copy from
    # an otherwise empty directory instead.
    $entryDir = Join-Path $work "entry"
    New-Item -ItemType Directory -Force -Path $entryDir | Out-Null
    $isolatedEntry = Join-Path $entryDir "compiled_entry.py"
    Copy-Item -LiteralPath $Entry -Destination $isolatedEntry -Force

    # --assume-yes-for-downloads: on Windows Nuitka refuses standalone/onefile
    # mode without Dependency Walker and asks interactively for permission to
    # fetch it. A CI shell answers "no (default non-interactive)" and the
    # compile dies. The tool is cached under LOCALAPPDATA after the first run.
    # Only Chudware's own modules are compiled to C; installed third-party packages stay
    # bytecode (packaging/nuitka_bytecode_flags.py), which is most of the closure.
    $bytecode = @(& $Python -I (Join-Path $Root "packaging/nuitka_bytecode_flags.py") (Join-Path $work "metadata"))
    if ($LASTEXITCODE -ne 0 -or $bytecode.Count -eq 0) { throw "could not list third-party packages for bytecode mode" }
    $productVersion = ($Version -split "-")[0] + ".0"
    $arguments = @(
        "-m", "nuitka", "--mode=standalone", "--remove-output",
        "--assume-yes-for-downloads",
        "--output-dir=$work", "--output-folder-name=sidecars", "--output-filename=chudware-worker.exe",
        "--nofollow-import-to=*.tests", "--nofollow-import-to=*.test_*",
        # The source of python-docx's default.docx, never read at run time. Its
        # [Content_Types].xml is the one name an MSIX (an OPC package) keeps for itself, so
        # MakeAppx stopped with 0x8007007b on it.
        "--noinclude-data-files=docx/templates/default-docx-template",
        "--product-name=Chudware", "--company-name=Chudware contributors",
        "--file-description=Chudware services", "--product-version=$productVersion",
        "--file-version=$productVersion",
        "--windows-icon-from-ico=$(Join-Path $Root 'assets\app.ico')",
        "--copyright=Copyright (c) 2026 Hunter Edmonds and Chudware contributors"
    ) + $includes + $bytecode + @($isolatedEntry)
    Push-Location $Root
    try {
        Write-Host "==> compiling the sidecars"
        Invoke-ReleasePython $arguments
    } finally {
        Pop-Location
    }

    # Both programs are this one build under two names. Each is started with --module, which
    # alone picks what it runs (services\compiled_entry.py), so the names only tell the two
    # apart in Task Manager and in MCP client settings. A Nuitka multidist build (several
    # --main) also makes one program, and picks its main by the name it was started under,
    # which would fail for a launcher that passes another argv[0].
    # --output-folder-name=sidecars makes Nuitka's folder sidecars.dist.
    $dist = Join-Path $work "sidecars.dist"
    $built = Join-Path $dist "chudware-worker.exe"
    if (-not (Test-Path -LiteralPath $built -PathType Leaf)) { throw "Nuitka did not produce $built" }
    Copy-Item -LiteralPath $built -Destination (Join-Path $dist "chudware-mcp.exe")
    # Fail here, not an hour later in MakeAppx: the Store package cannot hold this name.
    $reserved = @(Get-ChildItem -LiteralPath $dist -Recurse -Force -File | Where-Object Name -eq "[Content_Types].xml")
    if ($reserved.Count) { throw "the Store package cannot hold $($reserved[0].FullName)" }
    $destination = Join-Path $OutputDir "sidecars"
    if (Test-Path -LiteralPath $destination) { Remove-Item -LiteralPath $destination -Recurse -Force }
    Copy-Item -LiteralPath $dist -Destination $destination -Recurse
    Remove-Item -LiteralPath $work -Recurse -Force
}

function Assert-SourceFreePayload([string]$RootPath) {
    $forbiddenExtensions = @(".py", ".pyc", ".pyo", ".ts", ".tsx", ".js", ".jsx", ".map", ".pdb")
    $forbiddenDirectories = @("__pycache__", "node_modules", ".git", ".github", ".svn")
    # The sidecars folder also holds the data files of third-party packages, such as
    # Playwright's Node driver and jedi's typeshed stubs. Chudware's own code is compiled into
    # the programs, so only Python source and debug files are refused there.
    $sidecarFolder = (Join-Path $RootPath "sidecars") + [IO.Path]::DirectorySeparatorChar
    foreach ($item in (Get-ChildItem -LiteralPath $RootPath -Recurse -Force)) {
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "reparse point survived production staging: $($item.FullName)"
        }
        if ($item.FullName.StartsWith($sidecarFolder, [StringComparison]::OrdinalIgnoreCase)) {
            if (($item.PSIsContainer -and $item.Name -eq "__pycache__") -or
                (-not $item.PSIsContainer -and @(".py", ".pyc", ".pyo", ".pdb") -contains $item.Extension.ToLowerInvariant())) {
                throw "source/debug artifact survived production staging: $($item.FullName)"
            }
            continue
        }
        if ($item.PSIsContainer) {
            if ($forbiddenDirectories -contains $item.Name -or $item.Name.EndsWith(".dSYM", [StringComparison]::OrdinalIgnoreCase)) {
                throw "repository/debug directory survived production staging: $($item.FullName)"
            }
            continue
        }
        if ($item.FullName -eq (Join-Path $RootPath "omp_extension.ts")) { continue }
        if ($item.FullName.StartsWith((Join-Path $RootPath "sldprt") + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) { continue }
        if (($forbiddenExtensions -contains $item.Extension.ToLowerInvariant()) -or
            $item.Name.StartsWith("test_", [StringComparison]::OrdinalIgnoreCase) -or
            $item.Name -match "_test\.[^.]+$") {
            throw "source/test/debug artifact survived production staging: $($item.FullName)"
        }
    }
}

# Learned mesh-advisor runtime (the polymesh ONNX advisor).
#
# core/sim/mesher.cpp resolves the package relative to libchudware.dll. The flat Windows
# payload therefore keeps the four runtime artifacts beside the engine.
#
# The engine's own import table decides whether anything ships. An engine configured
# without the advisor imports no onnxruntime.dll and needs no package, so such a build
# stages nothing and stays valid. An advisor-linked engine whose package is incomplete would
# ship a permanently dead optimizer that silently falls back on every study, so that case
# fails here — before the manifest is hashed — instead of reaching a customer.
$AdvisorPackageDir = "polymesh-advisor"
$AdvisorRequiredFiles = @("model.onnx", "normalization.json", "clamps.json", "ood.json")

function Test-ImportsOnnxRuntime([string]$Binary) {
    # The import directory stores the DLL name as plain ASCII, so a byte scan answers "was
    # the advisor compiled in?" without dumpbin, which would drag a Visual Studio
    # environment into a script that otherwise needs none. ISO-8859-1 maps every byte to one
    # char, so IndexOf over the decoded image is an exact byte search.
    $image = [IO.File]::ReadAllText($Binary, [Text.Encoding]::GetEncoding(28591))
    return $image.IndexOf("onnxruntime.dll", [StringComparison]::OrdinalIgnoreCase) -ge 0
}

function Resolve-EngineBinary {
    if ($EngineBinary) {
        if (-not (Test-Path -LiteralPath $EngineBinary -PathType Leaf)) {
            throw "engine library not found: $EngineBinary"
        }
        return [IO.Path]::GetFullPath($EngineBinary)
    }
    $candidates = @(
        (Join-Path (Split-Path -Parent $HostBinary) "libchudware.dll"),
        (Join-Path (Split-Path -Parent $HostdBinary) "libchudware.dll"),
        (Join-Path $Root "build\windows-occt\bin\libchudware.dll"),
        (Join-Path $Root "build\windows-core\bin\libchudware.dll"),
        (Join-Path $Root "core\build\bin\Release\libchudware.dll")
    )
    $found = $candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if (-not $found) {
        throw ("libchudware.dll not found; the Windows release payload would have no engine. Searched: " +
            ($candidates -join "; ") + ". Build the windows-occt preset, or pass -EngineBinary.")
    }
    return [IO.Path]::GetFullPath($found)
}

function Stage-AdvisorRuntime([string]$Engine, [string]$RuntimeRoot) {
    $engineDir = Split-Path -Parent $Engine
    if (-not (Test-ImportsOnnxRuntime $Engine)) {
        Write-Host "==> engine imports no onnxruntime.dll: mesh advisor disabled, no advisor payload to stage"
        return
    }
    $ortSource = Join-Path $engineDir "onnxruntime.dll"
    if (-not (Test-Path -LiteralPath $ortSource -PathType Leaf)) {
        throw ("$Engine imports onnxruntime.dll but none is staged beside it in $engineDir. " +
            "Rebuild the engine so CMake stages the ONNX Runtime; the advisor cannot load without it.")
    }
    $sourcePackage = Join-Path $engineDir $AdvisorPackageDir
    foreach ($artifact in $AdvisorRequiredFiles) {
        $path = Join-Path $sourcePackage $artifact
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw ("$Engine imports onnxruntime.dll but its advisor package is incomplete: missing $path. " +
                "Rebuild the engine so CMake stages the advisor package; refusing to hash a payload whose optimizer is dead.")
        }
    }
    $runtimeRootFull = [IO.Path]::GetFullPath($RuntimeRoot)
    $destinationPackage = Join-Path $runtimeRootFull $AdvisorPackageDir
    New-Item -ItemType Directory -Force -Path $destinationPackage | Out-Null
    foreach ($artifact in $AdvisorRequiredFiles) {
        $source = Join-Path $sourcePackage $artifact
        $destination = Join-Path $destinationPackage $artifact
        # The engine build tree and the GUI runtime root are the same directory in some
        # layouts; Copy-Item onto itself is an error, and the file is already in place.
        if ([IO.Path]::GetFullPath($source) -ne [IO.Path]::GetFullPath($destination)) {
            Copy-Item -LiteralPath $source -Destination $destination -Force
        }
    }
    $ortDestination = Join-Path $runtimeRootFull "onnxruntime.dll"
    if ([IO.Path]::GetFullPath($ortSource) -ne [IO.Path]::GetFullPath($ortDestination)) {
        Copy-Item -LiteralPath $ortSource -Destination $ortDestination -Force
    }
    Write-Host "==> staged advisor package ($($AdvisorRequiredFiles.Count) artifacts) + onnxruntime.dll into $runtimeRootFull"
}

if ($CompileOnly) {
    Generate-ProtectedAssets
    Build-PythonSidecars
    Write-Host "==> compiled the sidecars in $OutputDir\sidecars"
    exit 0
}

$HostBuildDir = Get-VerifiedBinaryBuildDir $HostBinary "host GUI"
$HostdBuildDir = Get-VerifiedBinaryBuildDir $HostdBinary "chudware-hostd"

# Advisor closure first: it is a cheap check that fails packaging before the multi-minute
# Nuitka sidecar builds, and its output must be in the runtime root before
# services/installer/build_release.py copies that tree into the hashed payload.
$Engine = Resolve-EngineBinary
Stage-AdvisorRuntime $Engine (Split-Path -Parent ([IO.Path]::GetFullPath($HostBinary)))

Generate-ProtectedAssets
if ($PrebuiltDir) {
    $prebuilt = Join-Path $PrebuiltDir "sidecars"
    foreach ($name in $SidecarNames) {
        if (-not (Test-Path -LiteralPath (Join-Path $prebuilt "$name.exe") -PathType Leaf)) { throw "prebuilt sidecar missing: $prebuilt\$name.exe" }
    }
    $destination = Join-Path $OutputDir "sidecars"
    if (Test-Path -LiteralPath $destination) { Remove-Item -LiteralPath $destination -Recurse -Force }
    Copy-Item -LiteralPath $prebuilt -Destination $destination -Recurse
    Write-Host "==> staged the prebuilt sidecars"
} else {
    Build-PythonSidecars
}
Copy-Item -LiteralPath (Join-Path $Root "services\agent\omp_extension.ts") -Destination (Join-Path $OutputDir "omp_extension.ts") -Force
# Native SolidWorks/Parasolid reader, run by omp as Bun (core/doc/sldprt_native.cpp).
$SldprtOut = Join-Path $OutputDir "sldprt"
New-Item -ItemType Directory -Force -Path $SldprtOut | Out-Null
foreach ($name in @("src", "chudware_driver.js", "chudware_provenance.js", "chudware_nx.js", "LICENSE", "NOTICE", "SLDPRT_ARTIFACT.lock")) {
    Copy-Item -LiteralPath (Join-Path $Root "extern\sldprt\$name") -Destination $SldprtOut -Recurse -Force
}
Copy-Item -LiteralPath (Join-Path $Root "services\agent\prompts\omp_cad_system.md") -Destination (Join-Path $OutputDir "omp_cad_system.md") -Force
Assert-SourceFreePayload $OutputDir

Write-Host "==> built compiled release sidecars in $OutputDir"
Write-Host "==> verified host input: $HostBinary ($HostBuildDir)"
Write-Host "==> verified hostd input: $HostdBinary ($HostdBuildDir)"
Write-Host "==> release compiler pins: $ReleaseRequirements"
Write-Host "==> verified engine input: $Engine"
