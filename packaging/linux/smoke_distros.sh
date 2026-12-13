#!/usr/bin/env bash
# Install each Linux package on a clean distribution and build a part with it.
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
        "$1" bash -euo pipefail -c "($2) > /tmp/setup.log 2>&1 || { tail -30 /tmp/setup.log; exit 1; }
            '$3' --version
            python3 /smoke.py '$3'"; then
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
smoke archlinux:latest "pacman -Syu --noconfirm python libx11 libxcb fontconfig freetype2 \
    harfbuzz fribidi wayland alsa-lib libcups mesa libglvnd nss nspr expat gtk3" \
    /work/squashfs-root/AppRun
smoke ubuntu:26.04 "apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y \
    --no-install-recommends python3 /dist/Chudware.amd64.deb" /opt/chudware/AppRun
smoke fedora:44 "dnf -y install --setopt=install_weak_deps=False python3 \
    /dist/Chudware.x86_64.rpm" /opt/chudware/AppRun
exit "$failed"
