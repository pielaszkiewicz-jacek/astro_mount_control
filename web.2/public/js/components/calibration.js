/**
 * Calibration (web.2 / TailAdmin UI).
 * Bootstrap alignment and TPOINT pointing-model workflows.
 */
const CalibrationComponent = (() => {
  'use strict';
  const { $, parseAngle, formatRA, formatDec, formatNumber, formatDateTime, escapeHtml } = Utils;

  const selected = { bs: null, tp: null };

  function setResult(id, text, isError) {
    const el = document.getElementById(id);
    if (!el) return;
    el.textContent = text;
    el.className = `ta-result show${isError ? ' error' : ''}`;
  }

  function hideResult(id) {
    const el = document.getElementById(id);
    if (el) el.className = 'ta-result';
  }

  function modeLabel(mode) {
    return ['Manual', 'Hybrid', 'Automatic'][Number(mode)] || `Mode ${mode}`;
  }

  async function loadBootstrapStatus() {
    try {
      const s = await Api.getBootstrapStatus();
      const state = s.state || 'NOT_CALIBRATED';
      const badge = $('#bootstrap-status-badge');
      if (badge) {
        badge.textContent = state.replace(/_/g, ' ');
        badge.className = `status-badge ${s.calibrated ? 'calibrated' : (state === 'ERROR' ? 'error' : 'idle')}`;
      }
      const set = (id, value) => { const el = document.getElementById(id); if (el) el.textContent = value; };
      set('bootstrap-state', state);
      set('bootstrap-count', s.measurement_count ?? 0);
      set('bootstrap-alignment-error', s.measurement_count ? `${formatNumber(s.current_alignment_error_arcsec, 2)} ″` : '—');
      set('bootstrap-ready', s.ready_for_tpoint ? 'Yes' : 'No');
      set('bootstrap-mode', modeLabel(s.bootstrap_mode));
      set('bootstrap-encoder', s.encoder_type_absolute ? 'Absolute' : 'Relative');
    } catch (err) {
      setResult('bootstrap-result', err.message, true);
    }
  }

  async function loadTpointStatus() {
    try {
      const p = await Api.getTPointParameters();
      const badge = $('#tpoint-status-badge');
      if (badge) {
        badge.textContent = p.calibrated ? 'CALIBRATED' : 'INACTIVE';
        badge.className = `status-badge ${p.calibrated ? 'calibrated' : 'idle'}`;
      }
      const set = (id, value) => { const el = document.getElementById(id); if (el) el.textContent = value; };
      set('tpoint-calibrated', p.calibrated ? 'Yes' : 'No');
      set('tpoint-chi-squared', p.chi_squared != null ? formatNumber(p.chi_squared, 4) : '—');
      set('tpoint-coeff-count', Array.isArray(p.coefficients) ? p.coefficients.length : '—');
      set('tpoint-last-update', p.last_update ? formatDateTime(p.last_update) : '—');
    } catch (err) {
      setResult('tpoint-result', err.message, true);
    }
  }

  function fillExpected(prefix, obj) {
    if (!obj) return;
    const raEl = document.getElementById(`${prefix}-expected-ra`);
    const decEl = document.getElementById(`${prefix}-expected-dec`);
    if (raEl) raEl.value = Number(obj.ra_hours).toFixed(6);
    if (decEl) decEl.value = Number(obj.dec_degrees).toFixed(6);
    selected[prefix] = obj;
  }

  async function handleSearch(prefix) {
    const input = document.getElementById(`${prefix}-object-search`);
    const results = document.getElementById(`${prefix}-search-results`);
    if (!input || !results) return;
    const query = input.value.trim();
    if (!query) { results.innerHTML = ''; return; }
    results.innerHTML = '<div class="status-placeholder">Searching…</div>';
    try {
      const res = await Api.searchObjects({ query, limit: 8 });
      const objects = (res && res.objects) || [];
      if (!objects.length) {
        results.innerHTML = '<div class="ta-empty">No reference objects found.</div>';
        return;
      }
      results.innerHTML = objects.map((o, i) => `
        <div class="calibration-search-item" data-index="${i}">
          <span><strong>${escapeHtml(o.name || o.id)}</strong> <span class="muted small">${escapeHtml(o.catalog_name || '')}</span></span>
          <span class="mono small">${formatRA(o.ra_hours)} · ${formatDec(o.dec_degrees)}</span>
        </div>`).join('');
      results.querySelectorAll('.calibration-search-item').forEach((el) => {
        el.addEventListener('click', () => {
          const obj = objects[Number(el.dataset.index)];
          fillExpected(prefix, obj);
          App.showToast(`Selected ${obj.name || obj.id}`, 'success');
        });
      });
    } catch (err) {
      results.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
    }
  }

  function currentObserved() {
    const s = App.getLastState();
    return {
      ra: s && Number.isFinite(Number(s.current_ra)) ? Number(s.current_ra) : NaN,
      dec: s && Number.isFinite(Number(s.current_dec)) ? Number(s.current_dec) : NaN,
    };
  }

  function measurementPayload(prefix) {
    const expectedRa = parseAngle(document.getElementById(`${prefix}-expected-ra`).value, 'ra');
    const expectedDec = parseAngle(document.getElementById(`${prefix}-expected-dec`).value, 'dec');
    let observedRa = parseAngle(document.getElementById(`${prefix}-observed-ra`).value, 'ra');
    let observedDec = parseAngle(document.getElementById(`${prefix}-observed-dec`).value, 'dec');
    if (!Number.isFinite(observedRa) || !Number.isFinite(observedDec)) {
      const cur = currentObserved();
      observedRa = cur.ra;
      observedDec = cur.dec;
    }
    if (![expectedRa, expectedDec, observedRa, observedDec].every(Number.isFinite)) {
      throw new Error('Enter valid expected and observed coordinates (or connect the controller).');
    }
    return {
      observed_ra: observedRa,
      observed_dec: observedDec,
      expected_ra: expectedRa,
      expected_dec: expectedDec,
    };
  }

  async function addMeasurement(prefix) {
    const label = prefix === 'bs' ? 'bootstrap' : 'tpoint';
    try {
      const payload = measurementPayload(prefix);
      if (prefix === 'bs') await Api.addBootstrapMeasurement(payload);
      else await Api.addTPointMeasurement(payload);
      setResult(`${prefix}-result`, 'Measurement added.', false);
      App.showToast('Measurement added.', 'success');
      if (prefix === 'bs') loadBootstrapStatus(); else loadTpointStatus();
    } catch (err) {
      setResult(`${prefix}-result`, err.message, true);
      App.showToast(`${label} measurement failed: ${err.message}`, 'error');
    }
  }

  async function slewAndMeasure(prefix) {
    try {
      const payload = measurementPayload(prefix);
      await Api.slewToCoordinates(payload.expected_ra, payload.expected_dec);
      App.showToast('Slewing to reference object…', 'info');
      setTimeout(() => addMeasurement(prefix), 2500);
    } catch (err) {
      setResult(`${prefix}-result`, err.message, true);
      App.showToast(err.message, 'error');
    }
  }

  function init() {
    $('#btn-refresh-bootstrap')?.addEventListener('click', loadBootstrapStatus);
    $('#btn-refresh-tpoint')?.addEventListener('click', loadTpointStatus);

    $('#btn-run-bootstrap')?.addEventListener('click', async () => {
      try {
        const res = await Api.runBootstrap();
        const rmsRa = res.rmsRA ?? res.alignment_error_arcsec ?? res.alignment_error;
        const rmsDec = res.rmsDec;
        setResult('bootstrap-result', rmsRa != null
          ? `Alignment RMS: RA ${formatNumber(rmsRa, 2)} ″` + (rmsDec != null ? `, Dec ${formatNumber(rmsDec, 2)} ″` : '')
          : 'Bootstrap calibration completed.', false);
        App.showToast('Bootstrap calibration completed.', 'success');
        loadBootstrapStatus();
      } catch (err) {
        setResult('bootstrap-result', err.message, true);
        App.showToast(err.message, 'error');
      }
    });
    $('#btn-clear-bootstrap')?.addEventListener('click', async () => {
      try {
        await Api.clearBootstrapMeasurements();
        hideResult('bootstrap-result');
        App.showToast('Bootstrap measurements cleared.', 'success');
        loadBootstrapStatus();
      } catch (err) { App.showToast(err.message, 'error'); }
    });

    $('#btn-run-tpoint')?.addEventListener('click', async () => {
      try {
        await Api.runTPoint();
        setResult('tpoint-result', 'TPOINT calibration completed.', false);
        App.showToast('TPOINT calibration completed.', 'success');
        loadTpointStatus();
      } catch (err) {
        setResult('tpoint-result', err.message, true);
        App.showToast(err.message, 'error');
      }
    });
    $('#btn-clear-tpoint')?.addEventListener('click', async () => {
      try {
        await Api.clearTPointMeasurements();
        hideResult('tpoint-result');
        App.showToast('TPOINT measurements cleared.', 'success');
        loadTpointStatus();
      } catch (err) { App.showToast(err.message, 'error'); }
    });

    ['bs', 'tp'].forEach((prefix) => {
      document.getElementById(`btn-${prefix}-search`)?.addEventListener('click', () => handleSearch(prefix));
      document.getElementById(`${prefix}-object-search`)?.addEventListener('keydown', (e) => {
        if (e.key === 'Enter') { e.preventDefault(); handleSearch(prefix); }
      });
      document.getElementById(`btn-${prefix}-add`)?.addEventListener('click', () => addMeasurement(prefix));
      document.getElementById(`btn-${prefix}-slew-measure`)?.addEventListener('click', () => slewAndMeasure(prefix));
    });

    document.addEventListener('ui:tab', (e) => {
      if (e.detail === 'calibration') {
        loadBootstrapStatus();
        loadTpointStatus();
        const cur = currentObserved();
        if (Number.isFinite(cur.ra)) {
          if ($('#bs-observed-ra') && !$('#bs-observed-ra').value) $('#bs-observed-ra').value = cur.ra.toFixed(6);
          if ($('#bs-observed-dec') && !$('#bs-observed-dec').value) $('#bs-observed-dec').value = cur.dec.toFixed(6);
          if ($('#tp-observed-ra') && !$('#tp-observed-ra').value) $('#tp-observed-ra').value = cur.ra.toFixed(6);
          if ($('#tp-observed-dec') && !$('#tp-observed-dec').value) $('#tp-observed-dec').value = cur.dec.toFixed(6);
        }
      }
    });
  }

  function getSelectedObject() {
    return selected.bs || selected.tp || null;
  }

  return { init, loadBootstrapStatus, loadTpointStatus, getSelectedObject };
})();
