/**
 * Status dashboard (web.2 / TailAdmin UI).
 * Renders live mount telemetry and the axis-velocity chart.
 */
const StatusComponent = (() => {
  'use strict';
  const { $, formatNumber, formatRA, formatDec, formatAngle, formatDateTime, statusClass } = Utils;

  let lastState = null;
  let samples = { a1: [], a2: [] };
  const MAX_SAMPLES = 60;
  let lockedY = null;
  let chartBound = false;

  function item(label, value, mono) {
    return `<div class="ta-info-item"><span class="ta-info-label">${Utils.escapeHtml(label)}</span>` +
      `<span class="ta-info-value${mono ? ' mono' : ''}">${Utils.escapeHtml(value)}</span></div>`;
  }

  function yesNo(value) {
    return value ? 'Yes' : 'No';
  }

  function pierSide(value) {
    if (value === 0 || value === '0') return 'East';
    if (value === 1 || value === '1') return 'West';
    return value ? String(value) : '—';
  }

  function render(state) {
    lastState = state;
    if (!state) return;

    const badge = $('#status-badge');
    if (badge) {
      badge.textContent = state.status || 'UNKNOWN';
      badge.className = `status-badge ${statusClass(state.status)}`;
    }

    const ms = $('#mount-status-content');
    if (ms) {
      ms.innerHTML = [
        item('State', state.status || '—'),
        item('Encoders', yesNo(state.encoders_enabled)),
        item('Guider', yesNo(state.guider_active)),
        item('Pier side', pierSide(state.pier_side)),
        item('Meridian flip', yesNo(state.meridian_flipped)),
        item('Time to meridian', `${formatNumber(state.time_to_meridian, 1)} min`),
        item('TPOINT', yesNo(state.tpointCalibrated)),
        item('Timestamp', formatDateTime(state.timestamp)),
      ].join('');
    }

    const pos = state.position || {};
    const tel = state.telescope || {};
    const pEl = $('#position-content');
    if (pEl) {
      pEl.innerHTML = [
        item('Axis 1 (servo)', formatAngle(pos.axis1, 3), true),
        item('Axis 2 (servo)', formatAngle(pos.axis2, 3), true),
        item('Telescope axis 1', formatAngle(tel.axis1, 3), true),
        item('Telescope axis 2', formatAngle(tel.axis2, 3), true),
        item('RA (current)', formatRA(state.current_ra), true),
        item('Dec (current)', formatDec(state.current_dec), true),
        item('Rate RA', `${formatNumber(state.tracking_rate_ra, 3)} ″/s`, true),
        item('Rate Dec', `${formatNumber(state.tracking_rate_dec, 3)} ″/s`, true),
      ].join('');
    }

    const env = $('#environment-content');
    if (env) {
      env.innerHTML = [
        item('Temperature', `${formatNumber(state.temperature, 1)} °C`),
        item('Pressure', `${formatNumber(state.pressure, 1)} hPa`),
        item('Humidity', `${formatNumber(state.humidity, 1)} %`),
      ].join('');
    }

    const loc = state.location || {};
    const locEl = $('#location-content');
    if (locEl) {
      locEl.innerHTML = [
        item('Latitude', formatAngle(loc.latitude, 4), true),
        item('Longitude', formatAngle(loc.longitude, 4), true),
        item('Altitude', `${formatNumber(loc.altitude, 0)} m`),
        item('Source', loc.latitude != null ? 'Controller config' : 'Unavailable'),
      ].join('');
    }

    const tr = state.tracked_object;
    const trEl = $('#tracking-content');
    if (trEl) {
      trEl.innerHTML = [
        item('Object', tr && tr.name ? tr.name : '—'),
        item('RA', tr ? formatRA(tr.ra) : '—', true),
        item('Dec', tr ? formatDec(tr.dec) : '—', true),
        item('Error RA', tr ? `${formatNumber(tr.tracking_error_ra, 3)} ″` : '—', true),
        item('Error Dec', tr ? `${formatNumber(tr.tracking_error_dec, 3)} ″` : '—', true),
        item('Performance', `${formatNumber(state.tracking_performance, 1)} %`),
        item('Pointing error', `${formatNumber(state.pointing_error, 1)} ″`),
      ].join('');
    }

    pushSample(state.actual_rate_axis1, state.actual_rate_axis2);
    drawChart();

    // Footer mirror
    const fs = $('#footer-mount-state');
    if (fs) {
      fs.textContent = state.status || '—';
      fs.className = `status-badge ${statusClass(state.status)}`;
    }
    const fp = $('#footer-position');
    if (fp) fp.textContent = `${formatAngle(pos.axis1, 2)} / ${formatAngle(pos.axis2, 2)}`;
    const fo = $('#footer-object');
    if (fo) fo.textContent = tr && tr.name ? tr.name : '—';
    const lu = $('#last-update');
    if (lu) lu.textContent = new Date().toLocaleTimeString();
  }

  function pushSample(a1, a2) {
    samples.a1.push(Number(a1) || 0);
    samples.a2.push(Number(a2) || 0);
    while (samples.a1.length > MAX_SAMPLES) samples.a1.shift();
    while (samples.a2.length > MAX_SAMPLES) samples.a2.shift();
  }

  function smooth(data) {
    const ma = $('#vel-ma-toggle');
    const smoothEl = $('#vel-smooth-toggle');
    const winEl = $('#vel-ma-window');
    let out = data.slice();

    if (ma && ma.checked) {
      const win = Math.max(2, Math.min(30, Number(winEl && winEl.value) || 5));
      const arr = [];
      for (let i = 0; i < out.length; i++) {
        const start = Math.max(0, i - win + 1);
        let sum = 0;
        for (let j = start; j <= i; j++) sum += out[j];
        arr.push(sum / (i - start + 1));
      }
      out = arr;
    }
    if (smoothEl && smoothEl.checked && out.length > 1) {
      const alpha = 0.35;
      const arr = [out[0]];
      for (let i = 1; i < out.length; i++) arr.push(alpha * out[i] + (1 - alpha) * arr[i - 1]);
      out = arr;
    }
    return out;
  }

  function drawChart() {
    const canvas = $('#velocity-canvas');
    if (!canvas) return;
    const rect = canvas.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) return;

    const dpr = window.devicePixelRatio || 1;
    canvas.width = Math.round(rect.width * dpr);
    canvas.height = Math.round(rect.height * dpr);
    const ctx = canvas.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, rect.width, rect.height);

    const w = rect.width;
    const h = rect.height;
    const m = { top: 12, right: 18, bottom: 22, left: 46 };
    const plotW = w - m.left - m.right;
    const plotH = h - m.top - m.bottom;

    const a1 = smooth(samples.a1);
    const a2 = smooth(samples.a2);
    const all = a1.concat(a2);
    let min = Math.min(0, ...all);
    let max = Math.max(0, ...all);
    const lock = $('#vel-scale-lock');
    if (lock && lock.checked && lockedY) { min = lockedY.min; max = lockedY.max; }
    else if (max - min < 0.02) { min -= 0.01; max += 0.01; }
    const pad = (max - min) * 0.1;
    min -= pad; max += pad;

    const x = (i) => m.left + (a1.length <= 1 ? plotW / 2 : (i / Math.max(1, MAX_SAMPLES - 1)) * plotW);
    const y = (v) => m.top + plotH - ((v - min) / (max - min)) * plotH;

    // Grid
    ctx.strokeStyle = getComputedStyle(document.documentElement).getPropertyValue('--ta-border').trim() || '#e4e7ec';
    ctx.lineWidth = 1;
    ctx.font = '10px sans-serif';
    ctx.fillStyle = getComputedStyle(document.documentElement).getPropertyValue('--ta-muted').trim() || '#667085';
    for (let i = 0; i <= 4; i++) {
      const gy = m.top + (plotH / 4) * i;
      ctx.beginPath();
      ctx.moveTo(m.left, gy);
      ctx.lineTo(m.left + plotW, gy);
      ctx.stroke();
      const val = max - ((max - min) / 4) * i;
      ctx.fillText(val.toFixed(2), 4, gy + 3);
    }
    // Zero line
    ctx.strokeStyle = 'rgba(148, 163, 184, 0.6)';
    ctx.beginPath();
    ctx.moveTo(m.left, y(0));
    ctx.lineTo(m.left + plotW, y(0));
    ctx.stroke();

    function series(data, color) {
      if (data.length < 2) return;
      ctx.strokeStyle = color;
      ctx.lineWidth = 1.8;
      ctx.beginPath();
      for (let i = 0; i < data.length; i++) {
        const px = x(i + (MAX_SAMPLES - data.length));
        const py = y(data[i]);
        if (i === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py);
      }
      ctx.stroke();
    }
    series(a1, '#4fc3f7');
    series(a2, '#81c784');

    // Current values
    ctx.fillStyle = getComputedStyle(document.documentElement).getPropertyValue('--ta-muted').trim() || '#667085';
    ctx.fillText('Axis 1', m.left, h - 5);
    ctx.fillStyle = '#4fc3f7';
    ctx.fillText(`${(samples.a1[samples.a1.length - 1] || 0).toFixed(3)} °/s`, m.left + 46, h - 5);
    ctx.fillStyle = '#81c784';
    ctx.fillText(`Axis 2 ${(samples.a2[samples.a2.length - 1] || 0).toFixed(3)} °/s`, m.left + 160, h - 5);

    if (lock && lock.checked) {
      if (!lockedY) lockedY = { min, max };
    } else {
      lockedY = null;
    }
  }

  function redrawVelocityChart() {
    drawChart();
  }

  function init() {
    document.addEventListener('mount:status', (ev) => render(ev.detail));
    if (!chartBound) {
      chartBound = true;
      ['vel-ma-toggle', 'vel-smooth-toggle', 'vel-scale-lock', 'vel-ma-window'].forEach((id) => {
        const el = document.getElementById(id);
        if (el) el.addEventListener('change', () => { lockedY = null; drawChart(); });
      });
      window.addEventListener('resize', Utils.debounce(drawChart, 200));
      document.addEventListener('ui:tab', (ev) => {
        if (ev.detail === 'status') setTimeout(drawChart, 60);
      });
    }
    if (lastState) render(lastState);
  }

  return { init, render, redrawVelocityChart };
})();
