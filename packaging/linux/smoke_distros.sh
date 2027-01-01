#!/usr/bin/env bash
# Install each Linux package on a clean distribution and build a part with it, first over
# MCP and then in the app window. Then start its copilot again and again, with a chat each time.
#
#   packaging/linux/smoke_distros.sh <dir with the .AppImage, .deb and .rpm>
#
# The packages are built on Fedora, so a library only Fedora ships, or one newer than
# another distribution's, is invisible to every check made there. Needs docker (or podman:
# CONTAINER_ENGINE=podman).
set -euo pipefail
DIST="$(cd "$1" && pwd)"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ENGINE="${CONTAINER_ENGINE:-docker}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

failed=0
smoke() {  # image, setup commands, path of AppRun
    echo "==> $1"
    if "$ENGINE" run --rm --security-opt label=disable --shm-size=1g \
        -v "$DIST:/dist:ro" -v "$WORK:/work:ro" -v "$HERE/smoke_cold_start.py:/smoke.py:ro" \
        -v "$HERE/..:/packaging:ro" \
        "$1" bash -euo pipefail -c "($2) > /tmp/setup.log 2>&1 || { tail -30 /tmp/setup.log; exit 1; }
            '$3' --version
            python3 /smoke.py '$3'
            # A runtime and home directory of its own gives the window an engine of its own,
            # started with a display. A second start in its log means the first one died.
            export HOME=/tmp/window XDG_RUNTIME_DIR=/tmp/window/run CHUDWARE_SHOT=m1 LIBGL_ALWAYS_SOFTWARE=1
            install -d -m 700 \$HOME \$XDG_RUNTIME_DIR && cd \$HOME
            timeout 300 xvfb-run -a -s '-screen 0 1600x1000x24' '$3' --ui-screenshot shot.png > gui.log 2>&1 ||
                { tail -30 gui.log; exit 1; }
            log=\$HOME/.local/share/Chudware/logs/hostd.log
            grep -q 'm1: save ok=1' gui.log && [ \$(grep -c ' starting: ' \$log) = 1 ] ||
                { tail -30 gui.log \$log; exit 1; }
            echo 'window OK: part built, edited and saved on one engine'
            # The environment AppRun gives its programs: all of it before the line that starts one.
            root=\$(dirname '$3')
            sed -e \"s|^HERE=.*|HERE=\$root|\" -e '/--mcp/,\$d' '$3' > /tmp/apprun-env.sh
            . /tmp/apprun-env.sh
            python3 -B /packaging/smoke_sidecars.py --payload \"\$root/usr/bin\" --only parts
            python3 -B /packaging/smoke_copilot.py --payload \"\$root/usr/bin\""; then
        echo "==> $1: OK"
    else
        echo "==> $1: FAILED" >&2
        failed=1
    fi
}

cp "$DIST"/*.AppImage "$WORK/app.AppImage"
chmod +x "$WORK/app.AppImage"
(cd "$WORK" && ./app.AppImage --appimage-extract > /dev/null)

# An AppImage installs nothing, so this names what any desktop already has.
smoke archlinux:latest "pacman -Syu --noconfirm xorg-server-xvfb xorg-xauth python libx11 libxcb fontconfig freetype2 \
    harfbuzz fribidi wayland alsa-lib libcups mesa libglvnd nss nspr expat gtk3" \
    /work/squashfs-root/AppRun
smoke ubuntu:26.04 "apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y \
    --no-install-recommends python3 xvfb xauth libgl1-mesa-dri /dist/Chudware.amd64.deb" /opt/chudware/AppRun
smoke fedora:44 "dnf -y install --setopt=install_weak_deps=False python3 \
    xorg-x11-server-Xvfb xorg-x11-xauth mesa-dri-drivers /dist/Chudware.x86_64.rpm" /opt/chudware/AppRun
exit "$failed"
