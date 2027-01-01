#!/usr/bin/env bash
# Install the Fedora packages the Linux CI jobs need. The jobs run in a
# fedora:44 container because the core requires OCCT 7.9.x, which Fedora ships
# as opencascade-devel and Ubuntu does not.
#
#   install-fedora-deps.sh            native core + host build and ctest
#   install-fedora-deps.sh gate       + scripts/gate.sh extras (Xvfb, ngspice, CEF runtime)
#   install-fedora-deps.sh release    + packaging tools (AppImage, .deb, .rpm)
#
# Developers on Fedora can run the same script with sudo to provision a
# workstation that matches CI.
set -euo pipefail

packages=(
    # Toolchain
    gcc-c++ cmake ninja-build git make pkgconf-pkg-config binutils ccache
    # The product virtualenvs use Fedora 44's own Python 3.14: every pinned requirement
    # ships cp314 wheels.
    python3 python3-pip python3-devel
    # Core libraries
    opencascade-devel suitesparse-devel libcurl-devel gperftools-devel
    # KiCad CLI for electronics checks and fabrication output
    kicad
    # GLFW (X11 and Wayland backends), OpenGL, hostd tray
    libX11-devel libXrandr-devel libXinerama-devel libXcursor-devel libXi-devel libXext-devel
    libxkbcommon-devel wayland-devel wayland-protocols-devel mesa-libGL-devel mesa-libEGL-devel
    libappindicator-gtk3-devel
    # Archive and inspection tools used by fetch scripts and tests
    tar xz bzip2 zstd zip unzip curl file which findutils hostname procps-ng openssl
)

cef_runtime=(
    nss nspr atk at-spi2-atk cups-libs libdrm mesa-libgbm alsa-lib pango cairo
    libXcomposite libXdamage libXfixes libxshmfence dbus-libs
)

for profile in "$@"; do
    case "${profile}" in
        gate)
            packages+=("${cef_runtime[@]}" xorg-x11-server-Xvfb xorg-x11-xauth mesa-dri-drivers
                       ngspice rpm-build dpkg)
            ;;
        release)
            packages+=("${cef_runtime[@]}" xorg-x11-server-Xvfb xorg-x11-xauth mesa-dri-drivers
                       patchelf openblas-openmp rsync rpm-build dpkg desktop-file-utils
                       gtk-update-icon-cache)
            ;;
        *)
            echo "unknown profile: ${profile} (expected: gate, release)" >&2
            exit 2
            ;;
    esac
done

# tsflags= also installs documentation: some packages keep their licence text there, and
# packaging/collect_licenses.py ships it.
install_packages() {
    dnf -y install --setopt=install_weak_deps=False --setopt=tsflags= "$@" "${packages[@]}"
}
# Mirrors that sent 50 to 100 KB/s have held a gate job up for 40 minutes. Leave a mirror that
# stays below 200 KB/s for 20 s for the next one; if all of them are that slow, wait for them.
install_packages --setopt=minrate=200k --setopt=timeout=20 || install_packages
# The base image ships zstd already, and installing the list above can pull in a
# newer libzstd without touching it; the old binary then refuses the new library.
dnf -y upgrade --setopt=install_weak_deps=False zstd libzstd
dnf clean all
