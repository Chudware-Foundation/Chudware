// Waiting page for the Chudware public demo. No external assets, no inline script.
// While queued the page keeps one long-poll request in flight (/demo/status?wait=N), which
// holds its place in the queue even when the browser throttles a background tab's timers.
(() => {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const NOTES = {
    idle: 'Your workspace went to sleep after 15 minutes without activity. Your files are saved.',
    ended: 'Your workspace was put to sleep. Your files are saved.',
    admin_ended: 'The operator put your workspace to sleep. Your files are saved.',
    quota_exceeded: 'Your workspace kept growing far past its storage cap, so it was put to sleep. '
      + 'Your files are saved. Resume it: it stays open so you can download or delete files '
      + 'and get back under the cap.',
    queue_timeout: 'You were removed from the line because this page stopped checking in.',
    start_failed: 'Your workspace could not be started. Please try again.',
    container_exited: 'Your workspace stopped unexpectedly. Your saved files are still there; resume below.',
    shutdown: 'The demo restarted. Your saved files are still there; resume below.',
    workspace_deleted: 'Your saved workspace was deleted.',
    taken_over: 'Your session was closed because the demo was started in another browser on your '
      + 'network. Your files are saved.',
  };
  // The same notes for a visitor who never got a workspace (left the line, start failed).
  const EXPIRED_NOTES = {
    ended: 'You left the line.',
    taken_over: 'You were taken out of the line because the demo was started in another browser '
      + 'on your network.',
  };
  const REFUSALS = {
    queue_full: 'The line is full right now. Please try again in a few minutes.',
    rate_limited: 'You have joined too often. Please wait a few minutes.',
    session_ending: 'Your previous session is still closing. Try again in a few seconds.',
    cross_origin: 'This page must be opened directly at its own address.',
  };
  // ip_limit is not a plain message: it opens the #conflict panel with a take-over button.
  const HOLD_NOTES = {
    capacity: 'The server is busy right now. Your place is kept.',
    storage: 'The server is out of room for new workspaces right now. Your place is kept.',
  };

  let state = 'none';
  let eta = null;
  let etaSince = 0;
  let running = false;
  // Most joins are admitted within a second or two. The queue panel only appears
  // if the visitor is *still* queued after this grace period, so someone who gets
  // straight in never sees a queue flash past.
  const QUEUE_SHOW_AFTER_MS = 3000;
  let queuedAt = 0;
  let queueTimer = 0;
  let lastStatus = null;

  const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

  function show(name) {
    for (const id of ['intro', 'queue', 'starting', 'sleeping']) $(id).hidden = id !== name;
    if (name !== 'intro' && name !== 'sleeping') { showError(''); $('conflict').hidden = true; }
  }
  const fmtBytes = (n) => {
    if (!n && n !== 0) return '';
    const units = ['B', 'KiB', 'MiB', 'GiB'];
    let v = n, i = 0;
    while (v >= 1024 && i < units.length - 1) { v /= 1024; i += 1; }
    return (i ? v.toFixed(1) : String(v)) + ' ' + units[i];
  };

  function showError(message) {
    const el = $('error');
    el.textContent = message || '';
    el.hidden = !message;
  }

  function renderEta() {
    const el = $('eta');
    if (eta === null) {
      el.textContent = '';
      return;
    }
    const left = Math.max(0, eta - Math.round((performance.now() - etaSince) / 1000));
    el.textContent = left < 60 ? 'Estimated wait: under a minute (rough estimate)'
      : 'Estimated wait: about ' + Math.ceil(left / 60) + ' min (rough estimate)';
  }

  function render(s) {
    state = s.state;
    lastStatus = s;
    if (s.state !== 'queued') {
      queuedAt = 0;
      if (queueTimer) { clearTimeout(queueTimer); queueTimer = 0; }
    }
    if (s.max_sessions) $('max-sessions').textContent = String(s.max_sessions);
    $('load').textContent = s.state === 'queued' || s.state === 'starting'
      ? s.active_sessions + ' of ' + s.max_sessions + ' sessions running, ' + s.queue_length + ' waiting'
      : '';
    // Live availability only; the page text already describes the models and limits.
    const ai = [s.claude_available && 'Claude models', s.free_ai_available && 'free models'].filter(Boolean);
    $('ai').textContent = ai.length ? 'Right now: ' + ai.join(' and ') + ' available.'
      : 'Right now: no AI models are available. Modeling still works.';
    if (s.state === 'queued') {
      if (!queuedAt) {
        queuedAt = performance.now();
        queueTimer = setTimeout(() => { if (state === 'queued' && lastStatus) render(lastStatus); },
                                QUEUE_SHOW_AFTER_MS);
      }
      if (performance.now() - queuedAt < QUEUE_SHOW_AFTER_MS) {
        show('starting');            // admitted almost immediately: no queue flash
        return;
      }
      show('queue');
      $('position').textContent = String(s.position);
      $('capacity').textContent = HOLD_NOTES[s.note] || '';
      $('capacity').hidden = !HOLD_NOTES[s.note];
      eta = s.eta_seconds;
      etaSince = performance.now();
      renderEta();
    } else if (s.state === 'starting') {
      show('starting');
    } else if (s.state === 'sleeping') {
      show('sleeping');
      const size = s.workspace_bytes ? ' (' + fmtBytes(s.workspace_bytes) + ' saved)' : '';
      $('sleeping-detail').textContent = (NOTES[s.note] || 'Your workspace is saved.') + size;
    } else {
      show('intro');
      const note = $('notice');
      note.textContent = s.state === 'expired'
        ? (EXPIRED_NOTES[s.note] || NOTES[s.note] || 'Your session has ended.') : '';
      note.hidden = s.state !== 'expired';
      $('join').disabled = false;
    }
  }

  async function fetchStatus(wait) {
    const response = await fetch('/demo/status?wait=' + wait, {
      credentials: 'same-origin', cache: 'no-store', headers: { Accept: 'application/json' },
    });
    if (!response.ok) throw new Error('status ' + response.status);
    return response.json();
  }

  async function follow() {
    if (running) return;
    running = true;
    let failures = 0;
    try {
      for (;;) {
        try {
          const s = await fetchStatus(state === 'queued' || state === 'starting' ? 20 : 0);
          failures = 0;
          render(s);
          if (s.state === 'active') {
            location.replace('/app/');
            return;
          }
          if (s.state !== 'queued' && s.state !== 'starting') return;
        } catch (err) {
          failures += 1;
          if (!lastStatus) {      // never reached the server: still offer the button
            show('intro');
            if (failures >= 3) showError('Cannot reach the demo server right now. Still trying.');
          }
          await sleep(Math.min(15000, 1000 * failures));
        }
      }
    } finally {
      running = false;
    }
  }

  async function join(takeover) {
    const buttons = ['join', 'resume', 'takeover'].map($);
    for (const b of buttons) b.disabled = true;
    showError('');
    $('conflict').hidden = true;
    try {
      for (let attempt = 0; ; attempt += 1) {
        const response = await fetch('/demo/join' + (takeover ? '?takeover=1' : ''),
                                     { method: 'POST', credentials: 'same-origin' });
        const body = await response.json();
        if (response.ok) {
          render(body);
          if (body.state === 'none') showError('Your browser must accept cookies for this demo to work.');
          else follow();
          return;
        }
        const code = body && body.error && body.error.code;
        // A session that is still closing frees its slot within seconds: retry quietly.
        if (code === 'session_ending' && attempt < 5) {
          await sleep(1000 * (Number(response.headers.get('Retry-After')) || 3));
          continue;
        }
        if (code === 'ip_limit') {
          $('conflict').hidden = false;
          $('takeover').focus();
          return;
        }
        showError(REFUSALS[code] || 'Could not join the line. Please try again.');
        return;
      }
    } catch (err) {
      showError('Could not reach the server. Please try again.');
    } finally {
      for (const b of buttons) b.disabled = false;
    }
  }

  async function leave() {
    $('leave').disabled = true;
    try {
      const r = await fetch('/demo/end', { method: 'POST', credentials: 'same-origin' });
      if (r.ok) render(await r.json());
    } catch (err) {
      showError('Could not reach the server. Please try again.');
    } finally {
      $('leave').disabled = false;
    }
  }

  async function makeLink() {
    showError('');
    $('make-link').disabled = true;
    try {
      const r = await fetch('/demo/workspace/link', { method: 'POST', credentials: 'same-origin' });
      if (!r.ok) throw new Error('link ' + r.status);
      const body = await r.json();
      // In the fragment: never sent to the server, so never in a log.
      $('link').value = location.origin + '/#claim=' + body.token;
      $('link-box').hidden = false;
      $('link').select();
    } catch (err) {
      showError('Could not make a link. Please try again.');
    } finally {
      $('make-link').disabled = false;
    }
  }

  async function copyLink() {
    $('link').select();
    try {
      await navigator.clipboard.writeText($('link').value);
      $('copy-link').textContent = 'Copied';
    } catch (err) {
      $('copy-link').textContent = 'Select and copy';
    }
  }

  // Arriving through a transfer link: adopt that workspace in this browser.
  async function claim(token) {
    history.replaceState(null, '', location.pathname);
    try {
      const r = await fetch('/demo/workspace/claim', {
        method: 'POST', credentials: 'same-origin',
        headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ token }),
      });
      if (!r.ok) {
        show('intro');
        showError('That workspace link has expired or is not valid. Ask for a new one in the '
          + 'browser that has the workspace.');
        return false;
      }
      return true;
    } catch (err) {
      show('intro');
      showError('Could not reach the server. Please open the link again.');
      return false;
    }
  }

  async function deleteWorkspace() {
    if (!confirm('Delete your saved workspace and all its files? This cannot be undone.')) return;
    $('delete-workspace').disabled = true;
    showError('');
    try {
      const r = await fetch('/demo/workspace/delete', { method: 'POST', credentials: 'same-origin' });
      if (!r.ok) throw new Error('delete ' + r.status);
      render(await r.json());
    } catch (err) {
      showError('Could not delete the workspace. Please try again.');
    } finally {
      $('delete-workspace').disabled = false;
    }
  }

  $('join').addEventListener('click', () => join(false));
  $('resume').addEventListener('click', () => join(false));
  $('takeover').addEventListener('click', () => join(true));
  $('delete-workspace').addEventListener('click', deleteWorkspace);
  $('make-link').addEventListener('click', makeLink);
  $('copy-link').addEventListener('click', copyLink);
  $('leave').addEventListener('click', leave);
  setInterval(renderEta, 1000);
  const claimToken = location.hash.startsWith('#claim=') ? location.hash.slice(7) : '';
  // A link somebody else sent would otherwise quietly swap this browser onto their workspace,
  // where they can read whatever is saved next. Ask first.
  if (claimToken && confirm('Open the workspace from this link in this browser?\n\n'
      + 'It replaces any workspace this browser already has. Only continue if the link is '
      + 'your own.')) {
    claim(claimToken).then((ok) => { if (ok) follow(); });
  } else {
    if (claimToken) history.replaceState(null, '', location.pathname);
    follow();
  }
})();
