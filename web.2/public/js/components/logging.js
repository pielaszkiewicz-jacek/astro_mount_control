/**
 * Logging (web.2 / TailAdmin UI).
 * Controller log streaming (SSE) + browser console capture.
 */
const LoggingComponent = (() => {
  'use strict';
  const { $, escapeHtml } = Utils;

  let stream = null;
  let controllerLogs = [];
  let appLogs = [];
  let autoScroll = true;
  const MAX_LOGS = 5000;
  const MAX_APP_LOGS = 1000;

  function captureConsole() {
    ['log', 'info', 'warn', 'error', 'debug'].forEach((level) => {
      const original = console[level] ? console[level].bind(console) : function () {};
      console[level] = function (...args) {
        try {
          const msg = args.map((a) => {
            if (typeof a === 'string') return a;
            try { return JSON.stringify(a); } catch (_) { return String(a); }
          }).join(' ');
          pushAppLog(level === 'log' ? 'info' : level, msg);
        } catch (_) { /* never break logging */ }
        return original(...args);
      };
    });
  }

  function pushAppLog(level, message) {
    const now = new Date();
    appLogs.push({
      time: now.toLocaleTimeString(),
      level,
      message,
    });
    if (appLogs.length > MAX_APP_LOGS) appLogs.shift();
    if (isActiveTab('logging')) renderAppLogs();
  }

  function isActiveTab(name) {
    const p = document.getElementById(`panel-${name}`);
    return !!(p && p.classList.contains('active'));
  }

  function pushLogs(entries) {
    for (const entry of entries) {
      controllerLogs.push({
        timestamp: entry.timestamp || '',
        level: (entry.level || 'info').toLowerCase(),
        message: entry.message || '',
      });
    }
    if (controllerLogs.length > MAX_LOGS) controllerLogs = controllerLogs.slice(-MAX_LOGS);
    renderControllerLogs();
  }

  function matches(entry) {
    const level = $('#log-filter-level')?.value || 'ALL';
    if (level !== 'ALL' && entry.level !== level) return false;
    const q = ($('#log-filter-text')?.value || '').trim().toLowerCase();
    if (!q) return true;
    return `${entry.timestamp} ${entry.message}`.toLowerCase().includes(q);
  }

  function renderControllerLogs() {
    const el = $('#log-controller-content');
    if (!el) return;
    const filtered = controllerLogs.filter(matches);
    el.innerHTML = filtered.map((e) => `<div class="log-entry">
      <span class="log-time">${escapeHtml(e.timestamp)}</span>
      <span class="log-level ${escapeHtml(e.level)}">${escapeHtml(e.level)}</span>
      <span class="log-msg">${escapeHtml(e.message)}</span>
    </div>`).join('');
    const count = $('#log-count');
    if (count) count.textContent = `${filtered.length} / ${controllerLogs.length} entries`;
    if (autoScroll) el.scrollTop = el.scrollHeight;
  }

  function renderAppLogs() {
    const el = $('#log-app-content');
    if (!el) return;
    el.innerHTML = appLogs.map((e) => `<div class="log-entry">
      <span class="log-time">${escapeHtml(e.time)}</span>
      <span class="log-level ${escapeHtml(e.level)}">${escapeHtml(e.level)}</span>
      <span class="log-msg">${escapeHtml(e.message)}</span>
    </div>`).join('');
    el.scrollTop = el.scrollHeight;
  }

  async function loadControllerLogs() {
    try {
      const res = await Api.getLogs(500);
      controllerLogs = [];
      pushLogs((res && res.logs) || []);
    } catch (err) {
      const el = $('#log-controller-content');
      if (el) el.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
    }
  }

  function startStreaming() {
    if (stream) return;
    loadControllerLogs();
    renderAppLogs();
    try {
      stream = Api.streamLogs();
      stream.addEventListener('init', (ev) => {
        try {
          const payload = JSON.parse(ev.data);
          controllerLogs = [];
          pushLogs(payload.logs || []);
        } catch (_) { /* ignore */ }
      });
      stream.addEventListener('log', (ev) => {
        try { pushLogs(JSON.parse(ev.data) || []); } catch (_) { /* ignore */ }
      });
      stream.onerror = () => {
        // Browser reconnects automatically; avoid noisy rendering.
      };
    } catch (err) {
      pushAppLog('error', `Log stream failed: ${err.message}`);
    }
  }

  function stopStreaming() {
    if (stream) { stream.close(); stream = null; }
  }

  function bind() {
    $('#log-filter-level')?.addEventListener('change', renderControllerLogs);
    $('#log-filter-text')?.addEventListener('input', Utils.debounce(renderControllerLogs, 150));
    $('#log-reload')?.addEventListener('click', loadControllerLogs);
    $('#log-clear-controller')?.addEventListener('click', () => {
      controllerLogs = [];
      renderControllerLogs();
    });
    $('#log-clear-app')?.addEventListener('click', () => {
      appLogs = [];
      renderAppLogs();
    });
    $('#log-toggle-scroll')?.addEventListener('click', (e) => {
      autoScroll = !autoScroll;
      e.currentTarget.textContent = autoScroll ? 'Auto-scroll ON' : 'Auto-scroll OFF';
      e.currentTarget.classList.toggle('active', autoScroll);
    });
    document.addEventListener('ui:tab', (e) => {
      if (e.detail === 'logging') startStreaming();
      else stopStreaming();
    });
  }

  function init() {
    captureConsole();
    bind();
  }

  return { init, startStreaming, stopStreaming, renderAppLogs };
})();
