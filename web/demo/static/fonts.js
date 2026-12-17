// Web fonts for the front door's pages, loaded only after the window load event.
// A font referenced from CSS (or preloaded) holds the load event until the browser runs a
// rendering frame, which a hidden tab or an occluded window may not do for a long time:
// the page then stays "loading" and anything waiting for it (automation, extensions that
// inject at document_idle) waits with it. Loading them here keeps the load event at the
// moment the page's own files arrive; font-display swap covers the short fallback.
(() => {
  'use strict';
  const base = new URL('.', document.currentScript.src);
  const FONTS = [
    ['Chudware Sans', 'Rubik-VF.woff2', '300 900'],
    ['Chudware Mono', 'JetBrainsMono-Regular.woff2', '400'],
  ];
  function load() {
    for (const [family, file, weight] of FONTS) {
      const face = new FontFace(family, 'url("' + new URL(file, base) + '") format("woff2")',
                                { weight, display: 'swap' });
      document.fonts.add(face);
      face.load().catch(() => {});      // the fallback stack in waiting.css stays in use
    }
  }
  if (document.readyState === 'complete') load();
  else window.addEventListener('load', load, { once: true });
})();
