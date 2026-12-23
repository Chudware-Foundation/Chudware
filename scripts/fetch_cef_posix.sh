#!/usr/bin/env bash
# Reconstruct the exact SDK from authenticated archive bytes, never an existing
# extracted directory. Optional roots support bounded offline cache smoke tests.
set -euo pipefail
cache_root="${HOME}/chudware-cef-sdk"
destination_root="${HOME}/chudware-cef-sdk"
offline=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --cache-root) cache_root="$2"; shift 2 ;;
    --destination-root) destination_root="$2"; shift 2 ;;
    --offline) offline=1; shift ;;
    *) echo "Unknown argument: $1" >&2; exit 2 ;;
  esac
done
case "$(uname -s):$(uname -m)" in
  Linux:x86_64) flavor=linux64; sha256=c3000d1c405d083ecc8607908a1c211a1ea069c208a129de32d1fdf462381085 ;;
  Darwin:arm64) flavor=macosarm64; sha256=45a375d112040bd5b1aa38df1dedb6152b5bc44fd5cf5ee5fca85a3050aa7647 ;;
  Darwin:x86_64) flavor=macosx64; sha256=6f1e4bd48023e639dbdca3fa16beaffcefe2903fdace7cb45a1e5a0a7295acd8 ;;
  *) echo 'No authenticated CEF SDK identity for this OS/architecture' >&2; exit 1 ;;
esac
version='158.0.7+g8900448+chromium-158.0.8127.108'
sdk_name="cef_binary_${version}_${flavor}_minimal"
file="${sdk_name}.tar.bz2"
# SHA256 derived from inert HTTPS bytes after checking the primary upstream
# https://cef-builds.spotifycdn.com/index.json SHA1 before extraction/execution:
# Linux 8254a68ce46a6eff19c76ad964dcab5f5d50b02d;
# mac arm64 065a3f6ef3b792f634a000043e66904435a40b9f;
# mac x64 7bbdda4e68b311ad5b62aa163b64e3afbfd870c1.
url="https://cef-builds.spotifycdn.com/${file//+/%2B}"
mkdir -p "${cache_root}"
archive="${cache_root}/${file}"
if [ ! -f "${archive}" ]; then
  [ "${offline}" = 0 ] || { echo 'Authenticated CEF archive missing (offline)' >&2; exit 1; }
  curl --proto '=https' --proto-redir '=https' -fL --retry 3 -o "${archive}" "${url}"
fi
if command -v sha256sum >/dev/null 2>&1; then
  actual="$(sha256sum "${archive}")"
else
  actual="$(shasum -a 256 "${archive}")"
fi
actual="${actual%% *}"
[ "${actual}" = "${sha256}" ] || { echo 'CEF cached archive SHA-256 mismatch; refusing extraction' >&2; exit 1; }
mkdir -p "${destination_root}"
sdk="${destination_root}/${sdk_name}"
# Only the pinned managed SDK, not unrelated versions/platforms, is replaced.
rm -rf "${sdk}"
tar -xjf "${archive}" -C "${destination_root}"
[ -f "${sdk}/CMakeLists.txt" ] || { echo 'Authenticated CEF SDK layout mismatch' >&2; exit 1; }
printf '%s\n' "${sdk}"
