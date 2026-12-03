/**
 * Astro Mount Control — shared utilities (web.2 / TailAdmin UI).
 * Small, dependency-free helpers used by every component.
 */
const Utils = (() => {
  'use strict';

  const $ = (sel, root) => (root || document).querySelector(sel);
  const $$ = (sel, root) => Array.from((root || document).querySelectorAll(sel));

  function escapeHtml(value) {
    return String(value == null ? '' : value)
      .replace(/&/g, '\u0026amp;')
      .replace(/</g, '\u0026lt;')
      .replace(/>/g, '\u0026gt;')
      .replace(/"/g, '\u0026quot;')
      .replace(/'/g, '\u0026#39;');
  }

  function formatNumber(value, decimals = 2) {
    const n = Number(value);
    if (!Number.isFinite(n)) return '—';
    return n.toFixed(decimals);
  }

  function pad2(n) {
    return String(Math.floor(n)).padStart(2, '0');
  }

  /** Format RA given in hours as h m s. */
  function formatRA(hours) {
    const h = Number(hours);
    if (!Number.isFinite(h)) return '—';
    const total = ((h % 24) + 24) % 24;
    const hh = Math.floor(total);
    const mmFloat = (total - hh) * 60;
    const mm = Math.floor(mmFloat);
    const ss = (mmFloat - mm) * 60;
    return `${pad2(hh)}h ${pad2(mm)}m ${ss.toFixed(1).padStart(4, '0')}s`;
  }

  /** Format declination given in degrees as +dd° mm' ss". */
  function formatDec(degrees) {
    const d = Number(degrees);
    if (!Number.isFinite(d)) return '—';
    const sign = d < 0 ? '−' : '+';
    const abs = Math.abs(d);
    const dd = Math.floor(abs);
    const mmFloat = (abs - dd) * 60;
    const mm = Math.floor(mmFloat);
    const ss = (mmFloat - mm) * 60;
    return `${sign}${pad2(dd)}° ${pad2(mm)}' ${ss.toFixed(1).padStart(4, '0')}"`;
  }

  function formatAngle(value, decimals = 2) {
    const n = Number(value);
    if (!Number.isFinite(n)) return '—';
    return `${n.toFixed(decimals)}°`;
  }

  /**
   * Parse an angle input.  Accepts decimal numbers or sexagesimal text.
   * type = 'ra'  → returns hours
   * type = 'dec' → returns degrees
   * type = 'deg' → returns degrees
   */
  function parseAngle(input, type = 'dec') {
    if (typeof input === 'number') return input;
    const text = String(input == null ? '' : input).trim();
    if (!text) return NaN;

    const numeric = Number(text);
    if (Number.isFinite(numeric)) return numeric;

    const sign = /^-/.test(text) || /[−-]/.test(text.slice(0, 1)) ? -1 : 1;
    const parts = text.replace(/[+−-]/g, ' ').match(/\d+(?:\.\d+)?/g);
    if (!parts || parts.length === 0) return NaN;

    const [a, b = 0, c = 0] = parts.map(Number);
    const value = Math.abs(a) + b / 60 + c / 3600;
    return sign * value;
  }

  function parseNumber(value, fallback = 0) {
    const n = Number(value);
    return Number.isFinite(n) ? n : fallback;
  }

  function formatDuration(seconds) {
    const s = Number(seconds);
    if (!Number.isFinite(s) || s < 0) return '—';
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const sec = Math.floor(s % 60);
    if (h > 0) return `${h}h ${pad2(m)}m ${pad2(sec)}s`;
    if (m > 0) return `${m}m ${pad2(sec)}s`;
    return `${sec}s`;
  }

  function formatDateTime(value) {
    if (!value) return '—';
    let d;
    if (typeof value === 'number') d = new Date(value < 1e12 ? value * 1000 : value);
    else if (typeof value === 'object' && value.seconds !== undefined) d = new Date(Number(value.seconds) * 1000);
    else d = new Date(value);
    if (Number.isNaN(d.getTime())) return String(value);
    return d.toLocaleString();
  }

  function clamp(value, min, max) {
    return Math.min(max, Math.max(min, value));
  }

  function debounce(fn, wait = 250) {
    let t = null;
    return function debounced(...args) {
      if (t) clearTimeout(t);
      t = setTimeout(() => fn.apply(this, args), wait);
    };
  }

  function downloadJson(filename, data) {
    const blob = new Blob([JSON.stringify(data, null, 2)], { type: 'application/json' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = filename;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  }

  function titleCase(value) {
    return String(value || '')
      .toLowerCase()
      .replace(/_/g, ' ')
      .replace(/\b\w/g, (c) => c.toUpperCase());
  }

  function statusClass(status) {
    const s = String(status || '').toUpperCase();
    if (s.indexOf('ERROR') !== -1 || s.indexOf('FAULT') !== -1) return 'error';
    if (s.indexOf('TRACK') !== -1 || s.indexOf('SLEW') !== -1) return 'tracking';
    if (s.indexOf('PARK') !== -1) return 'parked';
    if (s.indexOf('IDLE') !== -1 || s.indexOf('READY') !== -1) return 'idle';
    return '';
  }

  /**
   * Mark angle inputs for the optional DMS/HMS display helper.  The web.2
   * components parse both decimal and sexagesimal text through parseAngle(),
   * so this is intentionally a light compatibility no-op that still marks the
   * inputs as enhanced.
   */
  function enhanceAllAngleInputs(container = document) {
    if (!container || typeof container.querySelectorAll !== 'function') return;
    container.querySelectorAll('input[data-angle-type]').forEach((input) => {
      input.setAttribute('data-angle-enhanced', '1');
    });
  }

  return {
    $, $$, escapeHtml, formatNumber, formatRA, formatDec, formatAngle,
    parseAngle, parseNumber, formatDuration, formatDateTime, clamp,
    debounce, downloadJson, titleCase, statusClass, enhanceAllAngleInputs,
  };
})();
