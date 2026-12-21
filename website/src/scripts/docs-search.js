const form = document.querySelector('[data-doc-search]');
const input = form?.querySelector('input');
const clear = form?.querySelector('[data-clear-search]');
const results = document.querySelector('[data-search-results]');
const article = document.querySelector('[data-doc-article]');

if (form && input && clear && results && article) {
  let index;
  let generation = 0;
  let pending = '';

  async function loadIndex() {
    const { createInstance } = await import('/pagefind/pagefind.js');
    const pagefind = createInstance({ basePath: '/pagefind/', noWorker: true });
    await pagefind.init();
    return pagefind;
  }

  // Invalidate a search even if the user only edited the text or cleared it.
  function dismiss() {
    generation++;
    pending = '';
    clear.hidden = !input.value;
    results.removeAttribute('aria-busy');
    results.replaceChildren();
    article.hidden = false;
  }

  function reset() {
    input.value = '';
    dismiss();
    input.focus();
  }

  clear.hidden = !input.value;
  clear.addEventListener('click', reset);
  input.addEventListener('input', dismiss);
  input.addEventListener('keydown', (event) => {
    if (event.key === 'Escape' && !event.isComposing && input.value) {
      event.preventDefault();
      reset();
    }
  });

  form.addEventListener('submit', async (event) => {
    event.preventDefault();
    const query = input.value.trim();
    if (!query) return dismiss();
    if (pending === query) return;

    const request = ++generation;
    pending = query;
    clear.hidden = false;
    article.hidden = true;
    const title = document.createElement('h1');
    title.textContent = 'Searching for “' + query + '”…';
    results.replaceChildren(title);
    results.setAttribute('aria-busy', 'true');
    results.scrollIntoView({ block: 'nearest' });

    try {
      // All overlapping queries wait for the same fully initialized index.
      index ??= loadIndex().catch((error) => {
        index = undefined;
        throw error;
      });
      const pagefind = await index;
      if (request !== generation) return;
      const search = await pagefind.search(query);
      if (request !== generation) return;
      const entries = await Promise.all(search.results.slice(0, 8).map((hit) => hit.data()));
      if (request !== generation) return;

      const list = document.createElement('ul');
      const seen = new Set();
      for (const entry of entries) {
        if (seen.has(entry.url)) continue;
        seen.add(entry.url);
        const item = document.createElement('li');
        const link = document.createElement('a');
        const summary = document.createElement('p');
        link.href = entry.url;
        link.textContent = entry.meta.title || entry.url;
        summary.textContent = entry.excerpt.replace(/<[^>]*>/g, '');
        item.append(link, summary);
        list.append(item);
      }
      const count = search.results.length > 8
        ? 'Showing ' + seen.size + ' of ' + search.results.length
        : String(seen.size);
      title.textContent = count + (count === '1' ? ' result' : ' results') + ' for “' + query + '”';
      if (seen.size) results.replaceChildren(title, list);
    } catch {
      if (request !== generation) return;
      title.textContent = 'Couldn’t search for “' + query + '”. Try again or clear the search.';
    } finally {
      if (request === generation) {
        pending = '';
        results.removeAttribute('aria-busy');
      }
    }
  });
}
