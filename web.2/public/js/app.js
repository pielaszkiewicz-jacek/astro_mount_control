/**
 * Astro Mount Control — application shell (web.2 / TailAdmin UI).
 * Navigation, polling, theme handling, toasts and component bootstrap.
 */
const App = (() => {
  'use strict';
  const { $, $$ } = Utils;

  const POLL_MS = 1000;
  const DB_POLL_MS = 15000;
  const SPLASH_MIN_MS = 3200;
  const SPLASH_MAX_MS = 6500;

  let lastState = null;
  let connected = false;
  let dbConnected = false;
  let currentTab = 'status';
  let pollTimer = null;
  let dbTimer = null;
  let splashStart = Date.now();
  let splashHidden = false;
  let splashCountdownTimer = null;

  const SERVICE_TABS = new Set([
    'camera', 'focuser', 'guider', 'pec', 'derotator', 'dome', 'weather',
    'power', 'sequencer', 'pulley', 'pidcal', 'notifications', 'lx200',
  ]);

  const SUBTITLES = {
    status: 'Real-time mount overview',
    control: 'Slew, jog and manage the mount',
    skymap: 'd3-celestial all-sky map',
    database: 'Catalogue search and curation',
    calibration: 'Bootstrap alignment and TPOINT',
    tracking: 'Ephemeris tracking',
    settings: 'Controller configuration',
    logging: 'Controller and application logs',
    tests: 'API diagnostics',
  };

  // ── Splash ────────────────────────────────────────────────────────────
  function updateSplashCountdown() {
    const el = $('#splash-countdown');
    if (!el) return;
    const remaining = Math.max(0, SPLASH_MIN_MS - (Date.now() - splashStart));
    el.textContent = `${Math.ceil(remaining / 1000)}s`;
  }

  function hideSplash() {
    if (splashHidden) return;
    splashHidden = true;
    const delay = Math.max(0, SPLASH_MIN_MS - (Date.now() - splashStart));
    setTimeout(() => {
      if (splashCountdownTimer) { clearInterval(splashCountdownTimer); splashCountdownTimer = null; }
      const el = $('#splash-screen');
      if (!el) return;
      el.classList.add('hidden');
      setTimeout(() => el.remove(), 500);
    }, delay);
  }

  // ── Toasts ────────────────────────────────────────────────────────────
  function showToast(message, type = 'info') {
    const container = $('#toast-container');
    if (!container) return;
    const toast = document.createElement('div');
    toast.className = `ta-toast ${type}`;
    toast.innerHTML = `<span class="ta-toast-dot"></span><span class="ta-toast-msg">${Utils.escapeHtml(message)}</span>` +
      '<button class="ta-toast-close" type="button" aria-label="Close">×</button>';
    const remove = () => {
      toast.style.opacity = '0';
      toast.style.transform = 'translateY(6px)';
      setTimeout(() => toast.remove(), 180);
    };
    toast.querySelector('.ta-toast-close').addEventListener('click', remove);
    container.appendChild(toast);
    setTimeout(remove, 3800);
  }

  // ── Theme / appearance ────────────────────────────────────────────────
  function getTheme() {
    try { return localStorage.getItem('astro-theme') || 'light'; } catch (_) { return 'light'; }
  }

  function setTheme(theme) {
    const next = ['light', 'dark', 'night'].includes(theme) ? theme : 'light';
    const html = document.documentElement;
    html.setAttribute('data-theme', next === 'night' ? 'dark' : next);
    html.classList.toggle('night', next === 'night');
    try { localStorage.setItem('astro-theme', next); } catch (_) { /* ignore */ }
    const sel = $('#theme-select');
    if (sel) sel.value = next;
    const meta = document.querySelector('meta[name="theme-color"]');
    if (meta) meta.setAttribute('content', next === 'light' ? '#f1f5f9' : '#101828');
  }

  function cycleTheme() {
    const order = ['light', 'dark', 'night'];
    const idx = order.indexOf(getTheme());
    setTheme(order[(idx + 1) % order.length]);
  }

  function setFontScale(scale) {
    const value = Utils.clamp(Number(scale) || 1, 0.8, 1.7);
    document.documentElement.style.setProperty('--ta-scale', String(value));
    try { localStorage.setItem('astro-font-scale', String(value)); } catch (_) { /* ignore */ }
    const el = $('#font-scale-slider');
    const label = $('#font-scale-value');
    if (el) el.value = value;
    if (label) label.textContent = `${Math.round(value * 100)}%`;
  }

  function setIconScale(scale) {
    const value = Utils.clamp(Number(scale) || 1, 0.8, 1.5);
    document.documentElement.style.setProperty('--ta-icon-scale', String(value));
    try { localStorage.setItem('astro-icon-scale', String(value)); } catch (_) { /* ignore */ }
    const el = $('#icon-scale-slider');
    const label = $('#icon-scale-value');
    if (el) el.value = value;
    if (label) label.textContent = `${Math.round(value * 100)}%`;
  }

  function setSidebarLayout(expanded) {
    document.body.classList.toggle('sidebar-collapsed', !expanded);
    try { localStorage.setItem('astro-sidebar', expanded ? 'expanded' : 'collapsed'); } catch (_) { /* ignore */ }
  }

  function setMobileMode(enabled) {
    document.body.classList.toggle('compact-mobile', !!enabled);
    try { localStorage.setItem('astro-mobile', enabled ? '1' : '0'); } catch (_) { /* ignore */ }
  }

  function initAppearance() {
    setTheme(getTheme());
    const scale = Number(localStorage.getItem('astro-font-scale')) || 1;
    const icon = Number(localStorage.getItem('astro-icon-scale')) || 1;
    setFontScale(scale);
    setIconScale(icon);
    const sidebar = localStorage.getItem('astro-sidebar');
    if (sidebar === 'collapsed') document.body.classList.add('sidebar-collapsed');
    if (localStorage.getItem('astro-mobile') === '1') document.body.classList.add('compact-mobile');

    // Injected icon scaling + compact mode rules (kept out of the base sheet).
    const style = document.createElement('style');
    style.textContent = `
      .tab-icon-svg, .ta-icon-btn svg, .ta-stat-icon, .ta-logo svg { transform: scale(var(--ta-icon-scale, 1)); transform-origin: center; }
      body.compact-mobile .ta-content { padding: 12px 10px 30px; }
      body.compact-mobile .ta-grid { gap: 12px; }
    `;
    document.head.appendChild(style);
  }

  // ── Navigation ────────────────────────────────────────────────────────
  function updatePageHeader(tab) {
    const title = $('#page-title');
    const subtitle = $('#page-subtitle');
    if (tab === 'tests') {
      if (title) title.textContent = I18n.t('tab.tests');
      if (subtitle) subtitle.textContent = I18n.t('tests.desc');
      return;
    }
    const btn = document.querySelector(`.tab-btn[data-tab="${tab}"]`);
    const label = btn ? btn.querySelector('.tab-label') : null;
    if (title) title.textContent = label ? label.textContent : tab;
    if (subtitle) subtitle.textContent = SUBTITLES[tab] || '';
  }

  function switchTab(tab) {
    if (!tab) return;
    currentTab = tab;
    $$('.tab-btn').forEach((b) => {
      const active = b.dataset.tab === tab;
      b.classList.toggle('active', active);
      b.setAttribute('aria-selected', active ? 'true' : 'false');
    });

    const isService = SERVICE_TABS.has(tab);
    const panelId = isService ? 'panel-service' : `panel-${tab}`;
    $$('.tab-panel').forEach((p) => p.classList.toggle('active', p.id === panelId));

    if (isService) {
      const svcBtn = document.querySelector(`.tab-btn[data-tab="${tab}"] .tab-label`);
      const title = $('#page-title');
      if (title) title.textContent = svcBtn ? svcBtn.textContent : tab;
      const subtitle = $('#page-subtitle');
      if (subtitle) subtitle.textContent = 'Service control panel';
    } else {
      updatePageHeader(tab);
    }

    if (window.innerWidth < 1024) document.body.classList.remove('sidebar-open');
    document.dispatchEvent(new CustomEvent('ui:tab', { detail: tab }));
    window.scrollTo({ top: 0, behavior: 'smooth' });
  }

  function initNavigation() {
    $$('.tab-btn').forEach((btn) => {
      btn.addEventListener('click', () => switchTab(btn.dataset.tab));
    });
    document.addEventListener('i18n:applied', () => updatePageHeader(currentTab));
  }

  // ── Polling ───────────────────────────────────────────────────────────
  function setConnection(ok) {
    connected = ok;
    const badge = $('#connection-indicator');
    if (!badge) return;
    badge.classList.toggle('connected', ok);
    badge.classList.toggle('disconnected', !ok);
    const label = badge.querySelector('.badge-label');
    if (label) label.textContent = ok ? 'Connected' : I18n.t('status.disconnected');
  }

  function setDbConnection(ok) {
    dbConnected = ok;
    const badge = $('#db-connection-indicator');
    if (!badge) return;
    badge.classList.toggle('connected', ok);
    badge.classList.toggle('disconnected', !ok);
    const label = badge.querySelector('.badge-label');
    if (label) label.textContent = ok ? 'DB Online' : I18n.t('status.db_off');
  }

  async function pollStatus() {
    try {
      const state = await Api.getStatus();
      lastState = state;
      setConnection(true);
      document.dispatchEvent(new CustomEvent('mount:status', { detail: state }));
    } catch (_) {
      setConnection(false);
    }
  }

  async function pollDb() {
    try {
      const health = await Api.getDbHealth();
      setDbConnection(!!(health && health.connected));
    } catch (_) {
      setDbConnection(false);
    }
  }

  function startPolling() {
    pollStatus();
    pollDb();
    pollTimer = setInterval(pollStatus, POLL_MS);
    dbTimer = setInterval(pollDb, DB_POLL_MS);
  }

  // ── External service visibility ───────────────────────────────────────
  async function applyExternalServices() {
    try {
      const flags = await Api.getExternalServices();
      document.querySelectorAll('.tab-btn[data-service]').forEach((btn) => {
        const key = btn.dataset.service;
        const enabled = flags && flags[key] === true;
        btn.style.display = enabled ? '' : 'none';
        if (!enabled && currentTab === key) switchTab('status');
      });
    } catch (err) {
      console.warn('[App] external services unavailable:', err.message);
    }
  }

  // ── Header / shell events ─────────────────────────────────────────────
  function initShell() {
    $('#sidebar-toggle')?.addEventListener('click', () => {
      if (window.innerWidth < 1024) document.body.classList.toggle('sidebar-open');
      else document.body.classList.toggle('sidebar-collapsed');
    });
    $('#sidebar-close')?.addEventListener('click', () => document.body.classList.remove('sidebar-open'));
    $('#sidebar-backdrop')?.addEventListener('click', () => document.body.classList.remove('sidebar-open'));

    $('#theme-toggle')?.addEventListener('click', cycleTheme);

    $('#lang-toggle')?.addEventListener('click', () => I18n.toggle());

    $('#fullscreen-toggle')?.addEventListener('click', async () => {
      try {
        if (document.fullscreenElement) await document.exitFullscreen();
        else await document.documentElement.requestFullscreen();
      } catch (err) { showToast(err.message, 'error'); }
    });

    document.addEventListener('fullscreenchange', () => {
      const btn = $('#fullscreen-toggle');
      if (btn) btn.classList.toggle('active', !!document.fullscreenElement);
    });

    window.addEventListener('online', () => { pollStatus(); pollDb(); });
  }

  // ── Diagnostics ───────────────────────────────────────────────────────
  function initTests() {
    $$('.test-api').forEach((btn) => {
      btn.addEventListener('click', async () => {
        const out = $('#test-output');
        const path = btn.dataset.path;
        if (out) out.textContent = `GET /api${path} …`;
        try {
          const res = await Api.get(path);
          if (out) out.textContent = JSON.stringify(res, null, 2);
        } catch (err) {
          if (out) out.textContent = `ERROR: ${err.message}`;
        }
      });
    });
  }

  // ── Boot ──────────────────────────────────────────────────────────────
  function init() {
    I18n.init();
    initAppearance();
    initShell();
    initNavigation();

    // Capture console early, then boot components.
    LoggingComponent.init();
    StatusComponent.init();
    ControlComponent.init();
    SettingsComponent.init();
    CalibrationComponent.init();
    DatabaseComponent.init();
    TrackingComponent.init();
    ServicesComponent.init();

    // The sky-map component is used unchanged from the original implementation.
    if (typeof SkyMapComponent !== 'undefined' && SkyMapComponent.init) {
      SkyMapComponent.init();
    }

    // Full Tests tab (mount simulation / orientation / diagnostics console).
    if (typeof DebugTestComponent !== 'undefined' && DebugTestComponent.init) {
      DebugTestComponent.init();
    }

    initTests();
    applyExternalServices();
    startPolling();

    if (splashCountdownTimer) clearInterval(splashCountdownTimer);
    splashCountdownTimer = setInterval(updateSplashCountdown, 200);
    updateSplashCountdown();

    // Initial panel state (index.html already marks Status active).
    switchTab('status');
    hideSplash();
    setTimeout(hideSplash, SPLASH_MAX_MS);
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init);
  } else {
    // Defer so the App public API is assigned before components call it.
    setTimeout(init, 0);
  }

  return {
    showToast,
    switchTab,
    getLastState: () => lastState,
    isConnected: () => connected,
    isDbConnected: () => dbConnected,
    getTheme,
    setTheme,
    cycleTheme,
    setFontScale,
    setIconScale,
    setSidebarLayout,
    setMobileMode,
  };
})();
