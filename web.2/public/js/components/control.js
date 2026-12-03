/**
 * Mount control (web.2 / TailAdmin UI).
 * Slew, object search, jog pad, emergency stop, home reference and state I/O.
 */
const ControlComponent = (() => {
  'use strict';
  const { $, parseAngle, formatRA, formatDec } = Utils;

  let lastState = null;
  let stepMode = false;
  let jogTimer = null;
  let jogAxis = null;
  let jogDir = 0;

  function toast(message, type) { App.showToast(message, type); }

  function currentSpeed() {
    return Math.max(0.01, Number($('#axis-speed-input')?.value) || Number($('#axis-speed')?.value) || 1);
  }
  function currentAccel() {
    return Math.max(0.1, Number($('#axis-accel-input')?.value) || 50);
  }
  function currentDecel() {
    return Math.max(0.1, Number($('#axis-decel-input')?.value) || 50);
  }
  function stepSize() {
    return Math.max(0.01, Number($('#axis-step-size')?.value) || 1);
  }

  function fillSlewFromObject(obj) {
    const ra = Number(obj.ra_hours);
    const dec = Number(obj.dec_degrees);
    if (Number.isFinite(ra)) $('#slew-ra').value = ra.toFixed(6);
    if (Number.isFinite(dec)) $('#slew-dec').value = dec.toFixed(6);
    App.showToast(`Loaded ${obj.name || 'object'}`, 'info');
  }

  async function searchSlewObjects() {
    const query = ($('#slew-object-search')?.value || '').trim();
    const results = $('#slew-search-results');
    if (!results) return;
    if (!query) { results.innerHTML = ''; return; }
    results.innerHTML = '<div class="status-placeholder">Searching…</div>';
    try {
      const res = await Api.searchObjects({ query, limit: 8 });
      const objects = (res && res.objects) || [];
      if (!objects.length) {
        results.innerHTML = '<div class="ta-empty">No objects found.</div>';
        return;
      }
      results.innerHTML = objects.map((o, i) => `
        <div class="calibration-search-item" data-index="${i}">
          <span><strong>${Utils.escapeHtml(o.name || o.id)}</strong>
            <span class="muted small"> ${Utils.escapeHtml(o.catalog_name || '')}</span></span>
          <span class="mono small">${formatRA(o.ra_hours)} · ${formatDec(o.dec_degrees)}</span>
        </div>`).join('');
      results.querySelectorAll('.calibration-search-item').forEach((el) => {
        el.addEventListener('click', () => {
          const obj = objects[Number(el.dataset.index)];
          if (obj) fillSlewFromObject(obj);
        });
      });
    } catch (err) {
      results.innerHTML = `<div class="ta-empty">${Utils.escapeHtml(err.message)}</div>`;
    }
  }

  async function doSlew(track) {
    const ra = parseAngle($('#slew-ra').value, 'ra');
    const dec = parseAngle($('#slew-dec').value, 'dec');
    if (!Number.isFinite(ra) || !Number.isFinite(dec)) {
      toast('Enter valid RA and Dec.', 'warning');
      return;
    }
    try {
      if (track) {
        await Api.trackObject(ra, dec);
        toast('Slewing and tracking.', 'success');
      } else {
        await Api.slewToCoordinates(ra, dec);
        toast('Slew command sent.', 'success');
      }
    } catch (err) {
      toast(err.message, 'error');
    }
  }

  function bindSlider(rangeId, inputId, labelId, decimals) {
    const range = document.getElementById(rangeId);
    const input = document.getElementById(inputId);
    const label = document.getElementById(labelId);
    if (!range || !input) return;
    const sync = (source) => {
      let value = Number(source.value);
      if (!Number.isFinite(value)) value = 0;
      range.value = value;
      input.value = value;
      if (label) label.textContent = value.toFixed(decimals);
    };
    range.addEventListener('input', () => sync(range));
    input.addEventListener('change', () => sync(input));
  }

  async function startJog(axis, dir) {
    if (stepMode) {
      try {
        await Api.axisMoveRelative(axis, dir * stepSize(), currentSpeed(), currentAccel(), currentDecel());
      } catch (err) { toast(err.message, 'error'); }
      return;
    }
    jogAxis = axis;
    jogDir = dir;
    try {
      await Api.axisMove(axis, dir * currentSpeed(), currentAccel());
    } catch (err) { toast(err.message, 'error'); }
  }

  async function stopJog() {
    if (jogTimer) { clearInterval(jogTimer); jogTimer = null; }
    if (jogAxis == null) return;
    const axis = jogAxis;
    jogAxis = null;
    jogDir = 0;
    try { await Api.axisStop(axis, currentDecel()); } catch (_) { /* ignore */ }
  }

  function bindAxisButton(id, axis, dir) {
    const btn = document.getElementById(id);
    if (!btn) return;
    btn.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      btn.classList.add('active');
      btn.setPointerCapture && btn.setPointerCapture(e.pointerId);
      startJog(axis, dir);
    });
    const release = (e) => {
      btn.classList.remove('active');
      stopJog();
      if (e && e.pointerId != null && btn.hasPointerCapture && btn.hasPointerCapture(e.pointerId)) {
        btn.releasePointerCapture(e.pointerId);
      }
    };
    btn.addEventListener('pointerup', release);
    btn.addEventListener('pointerleave', release);
    btn.addEventListener('pointercancel', release);
    btn.addEventListener('contextmenu', (e) => e.preventDefault());
  }

  function init() {
    $('#slew-form')?.addEventListener('submit', (e) => { e.preventDefault(); doSlew(false); });
    $('#btn-track')?.addEventListener('click', () => doSlew(true));
    $('#btn-slew-use-current')?.addEventListener('click', () => {
      if (!lastState) return;
      $('#slew-ra').value = Number(lastState.current_ra || 0).toFixed(6);
      $('#slew-dec').value = Number(lastState.current_dec || 0).toFixed(6);
    });
    $('#btn-slew-search')?.addEventListener('click', searchSlewObjects);
    $('#slew-object-search')?.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); searchSlewObjects(); } });

    $('#btn-stop')?.addEventListener('click', async () => {
      try { await Api.stopMount(); toast('Mount stopped.', 'success'); } catch (err) { toast(err.message, 'error'); }
    });
    $('#btn-park')?.addEventListener('click', async () => {
      try { await Api.parkMount(); toast('Parking.', 'success'); } catch (err) { toast(err.message, 'error'); }
    });
    $('#btn-unpark')?.addEventListener('click', async () => {
      try { await Api.unparkMount(); toast('Unparked.', 'success'); } catch (err) { toast(err.message, 'error'); }
    });
    $('#btn-clear-errors')?.addEventListener('click', async () => {
      try { await Api.clearErrors(); toast('Errors cleared.', 'success'); } catch (err) { toast(err.message, 'error'); }
    });

    bindAxisButton('btn-axis-up', 1, 1);
    bindAxisButton('btn-axis-down', 1, -1);
    bindAxisButton('btn-axis-left', 0, -1);
    bindAxisButton('btn-axis-right', 0, 1);

    const modeToggle = $('#axis-mode-toggle');
    modeToggle?.addEventListener('click', () => {
      stepMode = !stepMode;
      const label = $('#axis-mode-toggle-label');
      if (label) label.textContent = stepMode ? I18n.t('axis.mode_step') : I18n.t('axis.mode_velocity');
      const step = $('#axis-step-control');
      if (step) step.style.display = stepMode ? 'flex' : 'none';
    });

    $('#btn-emergency-stop')?.addEventListener('click', async () => {
      try { await Api.axisEmergencyStop(); toast('EMERGENCY STOP activated.', 'error'); } catch (err) { toast(err.message, 'error'); }
    });

    bindSlider('axis-speed', 'axis-speed-input', 'axis-speed-label', 2);
    bindSlider('axis-accel', 'axis-accel-input', 'axis-accel-label', 1);
    bindSlider('axis-decel', 'axis-decel-input', 'axis-decel-label', 1);

    $('#btn-home')?.addEventListener('click', async () => {
      const a1 = parseAngle($('#home-axis1').value, 'deg');
      const a2 = parseAngle($('#home-axis2').value, 'deg');
      if (!Number.isFinite(a1) || !Number.isFinite(a2)) { toast('Invalid home coordinates.', 'warning'); return; }
      try { await Api.homeMount(a1, a2); toast('Home reference set.', 'success'); } catch (err) { toast(err.message, 'error'); }
    });

    $('#btn-state-default-name')?.addEventListener('click', () => {
      const d = new Date();
      const p = (n) => String(n).padStart(2, '0');
      $('#state-file-name').value =
        `mount_state_${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())}_${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}.json`;
    });
    $('#btn-save-state')?.addEventListener('click', async () => {
      const filename = ($('#state-file-name').value || '').trim();
      if (!filename) { toast('Enter a filename first.', 'warning'); return; }
      try { const r = await Api.saveState(filename); toast(r.message || 'State saved.', 'success'); } catch (err) { toast(err.message, 'error'); }
    });
    $('#btn-load-state')?.addEventListener('click', async () => {
      const filename = ($('#state-file-name').value || '').trim();
      if (!filename) { toast('Enter a filename first.', 'warning'); return; }
      try { const r = await Api.loadState(filename); toast(r.message || 'State loaded.', 'success'); } catch (err) { toast(err.message, 'error'); }
    });

    document.addEventListener('mount:status', (ev) => {
      lastState = ev.detail;
      const calibrated = !!(lastState.bootstrap && lastState.bootstrap.calibrated);
      const badge = $('#axis-mode-badge');
      if (badge) {
        badge.textContent = calibrated ? I18n.t('axis.mode_high') : I18n.t('axis.mode_low');
        badge.className = `status-badge ${calibrated ? 'tracking' : 'idle'}`;
      }
      const text = $('#axis-mode-text');
      if (text) text.textContent = calibrated ? I18n.t('axis.mode_calibrated') : I18n.t('axis.mode_uncalibrated');
    });

    window.addEventListener('blur', stopJog);
    document.addEventListener('visibilitychange', () => { if (document.hidden) stopJog(); });
  }

  return { init };
})();
