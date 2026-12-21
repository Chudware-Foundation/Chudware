# Chudware

Chudware is open-source parametric CAD. I built it for my own engineering work, and that's
still what I use it for. It's a native C++ app on the
[OpenCASCADE](https://www.opencascade.com/) B-rep kernel, with constrained sketches, a real
feature history, assemblies, drawings, simulation and CAM, all saved in one native `.step+`
document. An AI copilot is built in, and an MCP server lets outside agents (Claude Code,
Codex, opencode) drive it too. Agents use the same sketches, relations and features you do, so
anything they build stays editable.

<p align="center">
  <img src="docs/media/ui-rover.png" alt="The Aries Mk IV rover's static model, 110 components, open in Chudware" width="900">
</p>

<p align="center">
  <a href="https://github.com/Chudware-Foundation/Chudware/releases/latest">Download</a> ·
  <a href="https://chudware.com">Website</a> ·
  <a href="https://chudware.com/gallery">Gallery</a> ·
  <a href="docs/README.md">Docs</a>
</p>

## Built with Chudware

These are real projects open in Chudware, not mockups. Each was designed in it and then built.

<p align="center">
  <img src="docs/media/rover-exploded.gif" alt="Exploded view animation of the rover top assembly" width="700">
</p>

| | |
|---|---|
| <img src="docs/media/ui-trueshot.png" alt="TrueShot assembly open in Chudware, with its mates and components in the FeatureManager"> | <img src="docs/media/ui-frame.png" alt="The rover's front frame weldment open in Chudware, with its feature history in the FeatureManager"> |
| **Assemblies and mates.** TrueShot, a vision-assisted clay shooting rig: 92 components held in place by mates, designed, printed and range-tested in 23 days. [Source CAD](https://github.com/Hunter-124/TrueShot/tree/HEAD/cad) | **Parametric part history.** The rover's front frame: tube members, gussets and every hole as editable features in one part's history, rebuilt from that history whenever a dimension changes. |

The rover at the top is the **Aries Mk IV**, a two-rider NASA HERC rover taken from first
sketch to final report: welded frame, fold-and-stow hinge, drivetrain, brakes, drawings, FEA
and a topology-optimized bulkhead. There's more in the [gallery](https://chudware.com/gallery).

## Simulation

Studies are saved in the part next to its features, so after a design change you re-run the
same fixtures and loads. This is the rover's rear upright: its saved static study in A36 steel,
solved on [Polyhedral-FEA](https://github.com/Hunter-124/Polyhedral-FEA) over 104k elements,
with von Mises stress on the deformed shape (exaggerated 318×). Minimum factor of safety: 3.9.

<p align="center">
  <img src="docs/media/ui-fea.png" alt="Static stress study of the rover's rear upright in Chudware, showing von Mises stress on the deformed part" width="900">
</p>

## What's in it

- **Modeling:** sketches with relations and driving dimensions, a feature history, sheet
  metal, weldments and surfaces. STEP, IGES, STL, DWG/DXF and more import and export.
- **Assemblies and drawings:** mates, motion studies, interference checks, exploded views,
  BOMs and drawing sheets.
- **Simulation:** structural FEA on [Polyhedral-FEA](https://github.com/Hunter-124/Polyhedral-FEA),
  topology optimization, CFD and piping networks.
- **Manufacturing and electronics:** CAM toolpaths, FDM/DFM checks and a KiCad 10 project hub.
- **Agents:** the built-in Copilot runs on [Oh My Pi](https://github.com/can1357/oh-my-pi) with
  your own model provider, and the MCP server connects any compatible agent.

## How it fits together

<p align="center">
  <img src="docs/media/architecture.svg" alt="Architecture: the Chudware app, browser app and external agents talk to chudware-hostd (libchudware on OpenCASCADE, Polyhedral-FEA and the Eigen, Spectra and CHOLMOD solvers) and to the Python services (MCP server, services worker, Oh My Pi Copilot runtime); external programs run as separate processes" width="900">
</p>

The app is a thin client over `chudware-hostd`, which hosts the C++ engine. Copyleft tools
such as CalculiX, OpenFOAM and KiCad only ever run as separate processes.
[ARCHITECTURE.md](docs/ARCHITECTURE.md) goes deeper.

## Get it

Windows and Linux installers are on the
[latest release](https://github.com/Chudware-Foundation/Chudware/releases/latest). There's no macOS
release yet.

To build from source on Fedora (for other platforms see the
[Windows guide](docs/reference/BUILD_WINDOWS.md), [`build.sh`](build.sh) and the
[CMake presets](CMakePresets.json)):

```bash
git clone https://github.com/Chudware-Foundation/Chudware.git && cd Chudware
sudo .github/scripts/install-fedora-deps.sh
PYTHON=python3.14 scripts/provision_venv.sh pytest
cmake -S core -B core/build-occt-linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHUDWARE_WITH_OCCT=ON
cmake -S host -B host/build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHUDWARE_ENABLE_CEF=OFF
./build.sh all
CHUDWARE_PYTHON="$PWD/.venv-mcp/bin/python" CHUDWARE_REPO="$PWD" ./host/build-linux/bin/chudware
```

You'll need a C++20 toolchain, CMake 3.24+, Ninja, OCCT 7.9.x and Python 3.14.

To connect an external agent, use **Settings > AI > Connect** in the app, or from a source
checkout (check the dry run first, since it edits client config files):

```bash
.venv-mcp/bin/python services/installer/setup_mcp_clients.py --python "$PWD/.venv-mcp/bin/python" --dry-run
.venv-mcp/bin/python services/installer/setup_mcp_clients.py --python "$PWD/.venv-mcp/bin/python"
```

The [Copilot setup](docs/dev/omp-integration.md) and the experimental
[browser deployment](web/README.md) each have their own guide.

## Status

Chudware is pre-1.0, so file formats and APIs can still change. I use it for real work
anyway and fix things as I hit them. If something breaks for you, open an issue.
Contributions are welcome: see [CONTRIBUTING.md](.github/CONTRIBUTING.md), and report security
issues privately through [SECURITY.md](.github/SECURITY.md).

## Code signing policy

Chudware has applied to sign its Windows releases through the SignPath Foundation; until then
they are unsigned. Once approved: free code signing provided by
[SignPath.io](https://signpath.io), certificate by [SignPath Foundation](https://signpath.org).
The [code signing policy](https://chudware.com/legal/code-signing/) lists what is signed and who
approves it, the [privacy policy](https://chudware.com/legal/privacy/) lists every network
connection the app makes, and the [Windows guide](https://chudware.com/docs/install-windows/)
covers uninstalling.

## License

My code is [MIT](LICENSE). SuiteSparse CHOLMOD, which is enabled when found, links
GPL-2.0-or-later code, so a binary distributed with it carries GPL obligations. Build with
`-DCHUDWARE_WITH_CHOLMOD=OFF` to leave it out.

Details are in the [third-party notices](THIRD_PARTY_NOTICES.md) and the
[license ledger](contracts/licenses.md).
