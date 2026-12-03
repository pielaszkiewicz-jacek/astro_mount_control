/**
 * Extended service panels (web.2 / TailAdmin UI).
 * One generic renderer drives camera, focuser, guider, PEC, derotator, dome,
 * weather, power, sequencer, pulley, PID calibration, notifications and LX200.
 */
const ServicesComponent = (() => {
  'use strict';
  const { $, escapeHtml, titleCase } = Utils;

  const SERVICES = {
    camera: {
      title: 'Camera', desc: 'Imaging camera, cooling, filter wheel and exposure control.',
      statusPath: '/camera/info',
      actions: [
        { label: 'Abort exposure', path: '/camera/abort' },
        { label: 'Expose', path: '/camera/expose', fields: [
          { key: 'exposure_time_s', label: 'Exposure (s)', type: 'number', value: 1, step: 0.1 },
          { key: 'gain', label: 'Gain', type: 'number', value: 0 },
          { key: 'offset', label: 'Offset', type: 'number', value: 0 },
          { key: 'binning', label: 'Binning', type: 'number', value: 1 },
        ] },
        { label: 'Cooler', path: '/camera/cooler', fields: [
          { key: 'target_c', label: 'Target °C', type: 'number', value: -10 },
          { key: 'enabled', label: 'Enabled', type: 'checkbox', value: true },
        ] },
        { label: 'Set filter', path: '/camera/filter', fields: [
          { key: 'position', label: 'Filter position', type: 'number', value: 0 },
        ] },
        { label: 'Select device', path: '/camera/select', fields: [
          { key: 'device', label: 'Device (empty = simulated)', type: 'text', value: '' },
        ] },
      ],
    },
    focuser: {
      title: 'Focuser', desc: 'Focus position, movement and autofocus routines.',
      statusPath: '/focuser/status',
      actions: [
        { label: 'Move', path: '/focuser/move', fields: [
          { key: 'position', label: 'Position', type: 'number', value: 0 },
          { key: 'speed', label: 'Speed', type: 'number', value: 100 },
        ] },
        { label: 'Halt', path: '/focuser/halt' },
        { label: 'Autofocus', path: '/focuser/autofocus', fields: [
          { key: 'start_position', label: 'Start', type: 'number', value: 0 },
          { key: 'end_position', label: 'End', type: 'number', value: 1000 },
          { key: 'step_size', label: 'Step', type: 'number', value: 10 },
        ] },
      ],
    },
    guider: {
      title: 'Guider', desc: 'ST4 guider status, calibration and configuration.',
      statusPath: '/guider/status',
      actions: [
        { label: 'Start guiding', path: '/guider/start' },
        { label: 'Stop guiding', path: '/guider/stop' },
        { label: 'Calibrate', path: '/guider/calibrate', fields: [
          { key: 'pulse_duration_ms', label: 'Pulse (ms)', type: 'number', value: 500 },
          { key: 'steps', label: 'Steps', type: 'number', value: 10 },
          { key: 'step_delay_ms', label: 'Step delay (ms)', type: 'number', value: 200 },
        ] },
        { label: 'Apply config', path: '/guider/config', json: true },
      ],
    },
    pec: {
      title: 'PEC', desc: 'Periodic error correction training and playback.',
      statusPath: '/pec/status',
      actions: [
        { label: 'Enable / disable', path: '/pec/enable', fields: [
          { key: 'enabled', label: 'Enabled', type: 'checkbox', value: true },
        ] },
        { label: 'Start training', path: '/pec/train/start', fields: [
          { key: 'worm_cycle_seconds', label: 'Worm cycle (s)', type: 'number', value: 638 },
          { key: 'num_harmonics', label: 'Harmonics', type: 'number', value: 4 },
          { key: 'duration_cycles', label: 'Cycles', type: 'number', value: 2 },
        ] },
        { label: 'Stop training', path: '/pec/train/stop' },
        { label: 'Save PEC', path: '/pec/save' },
        { label: 'Load PEC', path: '/pec/load' },
      ],
    },
    derotator: {
      title: 'Derotator', desc: 'Field rotation compensation and derotator motion.',
      statusPath: '/derotator/status',
      actions: [
        { label: 'Set mode', path: '/derotator/mode', fields: [
          { key: 'mode', label: 'Mode (0 off, 1 auto, 2 angle, 3 rate)', type: 'number', value: 1 },
        ] },
        { label: 'Set angle', path: '/derotator/angle', fields: [
          { key: 'angle_deg', label: 'Angle (°)', type: 'number', value: 0, step: 0.1 },
        ] },
        { label: 'Set rate', path: '/derotator/rate', fields: [
          { key: 'rate_deg_s', label: 'Rate (°/s)', type: 'number', value: 0, step: 0.001 },
        ] },
        { label: 'Home', path: '/derotator/home' },
      ],
    },
    dome: {
      title: 'Dome', desc: 'Dome shutter, azimuth and auto-sync control.',
      statusPath: '/dome/status',
      actions: [
        { label: 'Open', path: '/dome/open' },
        { label: 'Close', path: '/dome/close' },
        { label: 'Rotate', path: '/dome/rotate', fields: [
          { key: 'azimuth_deg', label: 'Azimuth (°)', type: 'number', value: 0, step: 0.1 },
        ] },
        { label: 'Park', path: '/dome/park' },
        { label: 'Unpark', path: '/dome/unpark' },
        { label: 'Home', path: '/dome/home' },
        { label: 'Halt', path: '/dome/halt' },
        { label: 'Auto-sync', path: '/dome/autosync', fields: [
          { key: 'enabled', label: 'Enabled', type: 'checkbox', value: true },
        ] },
      ],
    },
    weather: {
      title: 'Weather', desc: 'Weather station readings, rules and history.',
      statusPath: '/weather/status',
      actions: [
        { label: 'Fetch history', path: '/weather/history', method: 'GET' },
        { label: 'Apply rules', path: '/weather/rules', json: true },
      ],
    },
    power: {
      title: 'Power', desc: 'Power distribution outputs and history.',
      statusPath: '/power/status',
      actions: [
        { label: 'Set output', path: '/power/output', fields: [
          { key: 'output_id', label: 'Output ID', type: 'number', value: 0 },
          { key: 'enabled', label: 'Enabled', type: 'checkbox', value: true },
        ] },
        { label: 'Fetch history', path: '/power/history', method: 'GET' },
      ],
    },
    sequencer: {
      title: 'Sequencer', desc: 'Observation plan execution.',
      statusPath: '/sequencer/status',
      actions: [
        { label: 'Start', path: '/sequencer/start' },
        { label: 'Stop', path: '/sequencer/stop' },
        { label: 'Pause', path: '/sequencer/pause' },
        { label: 'Resume', path: '/sequencer/resume' },
        { label: 'Load plan', path: '/sequencer/load', json: true },
      ],
    },
    pulley: {
      title: 'Pulley', desc: 'Counterweight / pulley mechanism control.',
      statusPath: '/pulley/status',
      actions: [
        { label: 'Deploy', path: '/pulley/deploy', fields: [
          { key: 'position_percent', label: 'Position (%)', type: 'number', value: 100 },
          { key: 'speed_percent', label: 'Speed (%)', type: 'number', value: 50 },
        ] },
        { label: 'Retract', path: '/pulley/retract' },
        { label: 'Stop', path: '/pulley/stop' },
        { label: 'Set position', path: '/pulley/position', fields: [
          { key: 'position_percent', label: 'Position (%)', type: 'number', value: 50 },
          { key: 'speed_percent', label: 'Speed (%)', type: 'number', value: 50 },
        ] },
        { label: 'Home', path: '/pulley/home' },
        { label: 'Set speed', path: '/pulley/speed', fields: [
          { key: 'speed_percent', label: 'Speed (%)', type: 'number', value: 50 },
        ] },
      ],
    },
    pidcal: {
      title: 'PID calibration', desc: 'PID controller tuning and result storage.',
      statusPath: '/pidcal/status',
      actions: [
        { label: 'Start calibration', path: '/pidcal/start' },
        { label: 'Stop calibration', path: '/pidcal/stop' },
        { label: 'Save results', path: '/pidcal/save', fields: [
          { key: 'file_path', label: 'File path (optional)', type: 'text', value: '' },
        ] },
      ],
    },
    notifications: {
      title: 'Notifications', desc: 'Notification channels, rules and test messages.',
      statusPath: '/notifications/status',
      actions: [
        { label: 'Configure', path: '/notifications/configure', json: true },
        { label: 'Send test', path: '/notifications/test', fields: [
          { key: 'message', label: 'Message', type: 'text', value: 'Astro Mount test notification' },
        ] },
      ],
    },
    lx200: {
      title: 'LX200 bridge', desc: 'LX200 serial protocol bridge status.',
      statusPath: '/lx200/status',
      actions: [
        { label: 'Start bridge', path: '/lx200/start' },
        { label: 'Stop bridge', path: '/lx200/stop' },
      ],
    },
  };

  let activeKey = null;
  let pollTimer = null;

  function config() { return SERVICES[activeKey]; }

  function kvRows(obj) {
    if (!obj || typeof obj !== 'object') return '<div class="status-placeholder">No status data.</div>';
    const rows = Object.entries(obj).map(([k, v]) => {
      let display;
      if (v === null || v === undefined) display = '—';
      else if (typeof v === 'object') {
        display = `<code class="mono small">${escapeHtml(JSON.stringify(v))}</code>`;
      } else {
        display = escapeHtml(String(v));
      }
      return `<dt>${escapeHtml(titleCase(k))}</dt><dd>${display}</dd>`;
    });
    return `<dl class="ta-kv">${rows.join('')}</dl>`;
  }

  function actionFieldsMarkup(action, index) {
    if (action.json) {
      return `<div class="ta-field"><label>JSON body</label><textarea class="ta-textarea mono" data-action-json="${index}" rows="3">{}</textarea></div>`;
    }
    if (!action.fields) return '';
    return `<div class="ta-form-grid">${action.fields.map((f) => {
      const attr = `data-action-field="${index}" data-key="${f.key}"`;
      if (f.type === 'checkbox') {
        return `<label class="ta-check"><input type="checkbox" ${attr} ${f.value ? 'checked' : ''}> <span>${escapeHtml(f.label)}</span></label>`;
      }
      return `<div class="ta-field"><label>${escapeHtml(f.label)}</label>
        <input type="${f.type || 'text'}" class="ta-input" ${attr} value="${escapeHtml(f.value ?? '')}" step="${f.step || 'any'}"></div>`;
    }).join('')}</div>`;
  }

  function actionsMarkup(svc) {
    const plain = svc.actions.map((a, i) => ({ a, i })).filter(({ a }) => !a.fields && !a.json);
    const complex = svc.actions.map((a, i) => ({ a, i })).filter(({ a }) => a.fields || a.json);
    let html = '';
    if (plain.length) {
      html += `<div class="action-grid" style="margin-bottom:14px;">${plain.map(({ a, i }) =>
        `<button class="ta-btn ta-btn-secondary service-action" data-action-index="${i}">${escapeHtml(a.label)}</button>`).join('')}</div>`;
    }
    html += complex.map(({ a, i }) => `
      <details class="ta-details">
        <summary>${escapeHtml(a.label)}${a.method === 'GET' ? ' <span class="muted small">(GET)</span>' : ''}</summary>
        <div class="ta-details-body">
          ${actionFieldsMarkup(a, i)}
          <button class="ta-btn ta-btn-primary ta-btn-sm service-action" data-action-index="${i}">${escapeHtml(a.label)}</button>
        </div>
      </details>`).join('');
    return html;
  }

  function render() {
    const svc = config();
    if (!svc) return;
    const title = $('#service-title');
    const desc = $('#service-desc');
    if (title) title.textContent = svc.title;
    if (desc) desc.textContent = svc.desc;

    const content = $('#service-content');
    if (!content) return;
    content.innerHTML = `
      <div class="ta-grid">
        <div class="ta-card ta-col-span-2">
          <div class="ta-card-header"><h3 class="ta-card-title">Status</h3>
            <div class="ta-card-actions"><span class="ta-badge ta-badge-info">${escapeHtml(activeKey)}</span></div>
          </div>
          <div class="ta-card-body" id="service-status"><div class="status-placeholder">Loading…</div></div>
        </div>
        <div class="ta-card ta-col-span-2">
          <div class="ta-card-header"><h3 class="ta-card-title">Actions</h3></div>
          <div class="ta-card-body">${actionsMarkup(svc)}<pre id="service-result" class="ta-code" style="display:none;margin-top:14px;"></pre></div>
        </div>
      </div>`;

    content.querySelectorAll('.service-action').forEach((btn) => {
      btn.addEventListener('click', () => runAction(Number(btn.dataset.actionIndex)));
    });
    loadStatus();
  }

  function showResult(data, isError) {
    const el = $('#service-result');
    if (!el) return;
    el.style.display = 'block';
    el.textContent = typeof data === 'string' ? data : JSON.stringify(data, null, 2);
    el.style.color = isError ? 'var(--ta-danger)' : '';
  }

  async function runAction(index) {
    const svc = config();
    const action = svc && svc.actions[index];
    if (!action) return;
    let body = {};
    const jsonEl = document.querySelector(`[data-action-json="${index}"]`);
    if (jsonEl) {
      try { body = JSON.parse(jsonEl.value || '{}'); }
      catch (err) { showResult(`Invalid JSON: ${err.message}`, true); return; }
    } else {
      document.querySelectorAll(`[data-action-field="${index}"]`).forEach((el) => {
        if (el.type === 'checkbox') body[el.dataset.key] = el.checked;
        else if (el.type === 'number') body[el.dataset.key] = Number(el.value);
        else body[el.dataset.key] = el.value;
      });
    }
    try {
      const res = action.method === 'GET'
        ? await Api.serviceGet(action.path)
        : await Api.servicePost(action.path, body);
      showResult(res && (res.message || res), false);
      App.showToast(`${action.label}: OK`, 'success');
      loadStatus();
    } catch (err) {
      showResult(err.message, true);
      App.showToast(`${action.label}: ${err.message}`, 'error');
    }
  }

  async function loadStatus() {
    const svc = config();
    if (!svc || !svc.statusPath) return;
    const el = $('#service-status');
    try {
      const res = await Api.serviceGet(svc.statusPath);
      if (el) el.innerHTML = kvRows(res);
    } catch (err) {
      if (el) el.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
    }
  }

  function startPolling() {
    stopPolling();
    loadStatus();
    pollTimer = setInterval(loadStatus, 4000);
  }

  function stopPolling() {
    if (pollTimer) { clearInterval(pollTimer); pollTimer = null; }
  }

  function show(key) {
    if (!SERVICES[key]) return;
    activeKey = key;
    render();
    startPolling();
  }

  function init() {
    $('#btn-service-refresh')?.addEventListener('click', loadStatus);
    document.addEventListener('ui:tab', (e) => {
      if (SERVICES[e.detail]) show(e.detail);
      else stopPolling();
    });
  }

  return { init, show, SERVICES };
})();
