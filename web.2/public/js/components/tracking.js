/**
 * Ephemeris tracking (web.2 / TailAdmin UI).
 */
const TrackingComponent = (() => {
  'use strict';
  const { $, escapeHtml, formatRA, formatDec, formatNumber, formatDuration } = Utils;

  let pollTimer = null;

  function kv(rows) {
    return rows.map(([k, v]) => `<dt>${escapeHtml(k)}</dt><dd>${v}</dd>`).join('');
  }

  function setResult(text, isError) {
    const el = $('#tracking-result');
    if (!el) return;
    el.textContent = text;
    el.className = `ta-result show${isError ? ' error' : ''}`;
  }

  async function loadStatus() {
    try {
      const s = await Api.getTrackingStatus();
      const badge = $('#tracking-state-badge');
      const state = s.state || 'IDLE';
      if (badge) {
        badge.textContent = state.replace(/_/g, ' ');
        badge.className = `status-badge ${/TRACK|SLEW|WAIT|PREDICT/.test(state) ? 'tracking' : (state === 'ERROR' ? 'error' : 'idle')}`;
      }
      const pos = s.current_position || {};
      const target = s.target_position || {};
      const el = $('#tracking-status-content');
      if (el) {
        el.innerHTML = kv([
          ['Object', escapeHtml(s.object_name || s.object_id || '—')],
          ['Object ID', escapeHtml(s.object_id || '—')],
          ['Current RA', formatRA(pos.ra)],
          ['Current Dec', formatDec(pos.dec)],
          ['Target RA', formatRA(target.ra)],
          ['Target Dec', formatDec(target.dec)],
          ['Position error', s.position_error_arcsec != null ? `${formatNumber(s.position_error_arcsec, 2)} ″` : '—'],
          ['RA rate', s.ra_rate != null ? `${formatNumber(s.ra_rate, 4)} ″/s` : '—'],
          ['Dec rate', s.dec_rate != null ? `${formatNumber(s.dec_rate, 4)} ″/s` : '—'],
          ['Time remaining', s.time_remaining_seconds != null ? formatDuration(s.time_remaining_seconds) : '—'],
          ['Earth rotation', s.earth_rotation_corrected ? 'Corrected' : 'Not applied'],
          ['Error', escapeHtml(s.error_message || '—')],
        ]);
      }
      const active = ['SLEWING_TO_START', 'WAITING_AT_START', 'TRACKING', 'PREDICTING'].includes(state);
      const start = $('#btn-tracking-start');
      const stop = $('#btn-tracking-stop');
      if (start) start.disabled = active;
      if (stop) stop.disabled = !active;
    } catch (err) {
      const el = $('#tracking-status-content');
      if (el) el.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
    }
  }

  async function loadMetrics() {
    try {
      const m = await Api.getTrackingMetrics();
      const el = $('#tracking-metrics-content');
      if (!el) return;
      if (!m || !m.object_id) {
        el.innerHTML = '<div class="status-placeholder">No tracking metrics available.</div>';
        return;
      }
      el.innerHTML = kv([
        ['Object', escapeHtml(m.object_name || m.object_id)],
        ['Type', escapeHtml(m.object_type || '—')],
        ['Total time', formatDuration(m.total_track_time_seconds)],
        ['Avg position error', m.avg_position_error_arcsec != null ? `${formatNumber(m.avg_position_error_arcsec, 2)} ″` : '—'],
        ['Max position error', m.max_position_error_arcsec != null ? `${formatNumber(m.max_position_error_arcsec, 2)} ″` : '—'],
        ['Avg rate error', m.avg_tracking_rate_error != null ? `${formatNumber(m.avg_tracking_rate_error, 4)} ″/s` : '—'],
        ['Predictions', m.prediction_count != null ? escapeHtml(m.prediction_count) : '—'],
        ['Prediction accuracy', m.prediction_accuracy != null ? `${formatNumber(m.prediction_accuracy, 2)} ″` : '—'],
        ['Earth rotation', m.earth_rotation_applied ? 'Applied' : 'Not applied'],
      ]);
    } catch (err) {
      const el = $('#tracking-metrics-content');
      if (el) el.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
    }
  }

  function startPolling() {
    if (pollTimer) return;
    loadStatus();
    loadMetrics();
    pollTimer = setInterval(() => { loadStatus(); loadMetrics(); }, 2000);
  }

  function stopPolling() {
    if (pollTimer) { clearInterval(pollTimer); pollTimer = null; }
  }

  function bind() {
    $('#btn-tracking-start')?.addEventListener('click', async () => {
      const id = ($('#tracking-object-id')?.value || '').trim();
      if (!id) { App.showToast('Enter an object ID.', 'warning'); return; }
      try {
        const res = await Api.startTracking(id);
        setResult(res.message || 'Tracking started.', false);
        App.showToast(res.message || 'Tracking started.', 'success');
        startPolling();
      } catch (err) { setResult(err.message, true); App.showToast(err.message, 'error'); }
    });
    $('#btn-tracking-stop')?.addEventListener('click', async () => {
      try {
        await Api.stopTracking();
        setResult('Tracking stopped.', false);
        App.showToast('Tracking stopped.', 'success');
        loadStatus();
      } catch (err) { setResult(err.message, true); }
    });
    $('#btn-tracking-clear')?.addEventListener('click', async () => {
      try {
        await Api.clearTrackingCache();
        setResult('Ephemeris cache cleared.', false);
        App.showToast('Cache cleared.', 'success');
      } catch (err) { setResult(err.message, true); }
    });
    $('#btn-tracking-start-data')?.addEventListener('click', async () => {
      try {
        const parsed = JSON.parse($('#tracking-json')?.value || '{}');
        // Accept either a full EphemerisTrackRequest ({ ephemeris, ... }) or a
        // bare EphemerisData object ({ object_id, points, ... }).
        const data = parsed.ephemeris ? parsed : { ephemeris: parsed };
        const res = await Api.startTrackingWithData(data);
        setResult(res.message || 'Tracking started with data.', false);
        App.showToast('Tracking started with data.', 'success');
        startPolling();
      } catch (err) { setResult(err.message, true); App.showToast(err.message, 'error'); }
    });
    $('#btn-tracking-upload')?.addEventListener('click', async () => {
      const file = $('#tracking-file')?.files && $('#tracking-file').files[0];
      if (!file) { App.showToast('Choose an ephemeris JSON file.', 'warning'); return; }
      try {
        const data = JSON.parse(await file.text());
        await Api.uploadEphemeris(data);
        setResult('Ephemeris uploaded.', false);
        App.showToast('Ephemeris uploaded.', 'success');
      } catch (err) { setResult(err.message, true); }
    });

    document.addEventListener('ui:tab', (e) => {
      if (e.detail === 'tracking') startPolling();
      else stopPolling();
    });
  }

  function init() { bind(); }

  return { init, startPolling, stopPolling };
})();
