/**
 * Stable download links for the latest Chudware release.
 *
 *   /dl/windows          Windows installer (Inno Setup .exe)
 *   /dl/windows-msi      Windows .msi
 *   /dl/linux-deb        Debian / Ubuntu package
 *   /dl/linux-rpm        Fedora / RHEL / openSUSE package
 *   /dl/linux-appimage   portable AppImage
 *   /dl/latest.json      version, release page and each file's name, size and link
 *
 * Most release file names carry the version, so a static page cannot link to them directly.
 * This reads GitHub's "latest release" (stable releases only; prereleases are never
 * latest), caches it at the edge for ten minutes, and redirects to the file on GitHub's
 * download CDN. GitHub's API limits anonymous callers per IP, and Cloudflare shares its
 * egress IPs, so a refused call falls back to the version in the releases/latest web
 * redirect and the release's fixed file names (no sizes). Only when both fail does a link
 * fall back to the release page.
 */

const REPO = 'Chudware-Foundation/Chudware';
const RELEASE_PAGE = `https://github.com/${REPO}/releases/latest`;
const API = `https://api.github.com/repos/${REPO}/releases/latest`;
const CACHE_SECONDS = 600;

// One entry per stable link: each release file's name for a version (packaging/ names them).
// Releases up to 0.3.0 put the version in the .deb and .rpm names.
const versionedPackages = (v) => /^0\.([0-2]\.|3\.0(-|$))/.test(v);
const ASSETS = {
  windows: { label: 'Windows installer', name: (v) => `Chudware-Setup-${v}-x86_64.exe` },
  'windows-msi': { label: 'Windows MSI', name: (v) => `Chudware-${v}-x86_64.msi` },
  'linux-deb': { label: 'Linux .deb', name: (v) => versionedPackages(v) ? `chudware_${v}_amd64.deb` : 'Chudware.amd64.deb' },
  'linux-rpm': { label: 'Linux .rpm', name: (v) => versionedPackages(v) ? `chudware-${v}-1.x86_64.rpm` : 'Chudware.x86_64.rpm' },
  'linux-appimage': { label: 'Linux AppImage', name: (v) => `Chudware-${v}-linux-x86_64.AppImage` },
};
const FALLBACK_CACHE_SECONDS = 60;

function cached(context, key, summary, seconds) {
  context.waitUntil(caches.default.put(key, new Response(JSON.stringify(summary), {
    headers: { 'Content-Type': 'application/json', 'Cache-Control': `public, max-age=${seconds}` },
  })));
  return summary;
}

// The version from github.com/<repo>/releases/latest, which redirects to .../tag/v<version>.
async function latestFromRedirect(context, key) {
  const response = await fetch(RELEASE_PAGE, { method: 'HEAD', redirect: 'manual' });
  const match = /\/releases\/tag\/v([^/?#]+)$/.exec(response.headers.get('Location') || '');
  if (!match) throw new Error(`GitHub release redirect answered ${response.status}`);
  const version = decodeURIComponent(match[1]);
  const summary = { version, page: `https://github.com/${REPO}/releases/tag/v${version}`, files: {} };
  for (const [id, { label, name }] of Object.entries(ASSETS)) {
    summary.files[id] = {
      label, name: name(version),
      url: `https://github.com/${REPO}/releases/download/v${version}/${name(version)}`,
    };
  }
  return cached(context, key, summary, FALLBACK_CACHE_SECONDS);
}

async function latestRelease(context) {
  const key = new Request(API);
  const hit = await caches.default.match(key);
  if (hit) return hit.json();
  const response = await fetch(API, {
    headers: { Accept: 'application/vnd.github+json', 'User-Agent': 'chudware.com-downloads' },
  });
  if (!response.ok) return latestFromRedirect(context, key);
  const release = await response.json();
  const version = String(release.tag_name || '').replace(/^v/, '');
  const summary = { version, published: release.published_at, page: release.html_url || RELEASE_PAGE, files: {} };
  for (const [id, { label, name }] of Object.entries(ASSETS)) {
    const asset = (release.assets || []).find((a) => a.name === name(version));
    if (asset) {
      summary.files[id] = { label, name: asset.name, size: asset.size, url: asset.browser_download_url };
    }
  }
  return cached(context, key, summary, CACHE_SECONDS);
}

export async function onRequestGet(context) {
  const asset = String(context.params.asset || '');
  let release;
  try {
    release = await latestRelease(context);
  } catch {
    release = null;
  }
  if (asset === 'latest.json') {
    if (!release) return new Response('{"error":"release information unavailable"}', { status: 503, headers: { 'Content-Type': 'application/json' } });
    return new Response(JSON.stringify(release), {
      headers: { 'Content-Type': 'application/json', 'Cache-Control': `public, max-age=${CACHE_SECONDS}` },
    });
  }
  if (!(asset in ASSETS)) return new Response('Not found', { status: 404 });
  const file = release && release.files[asset];
  return Response.redirect(file ? file.url : RELEASE_PAGE, 302);
}
