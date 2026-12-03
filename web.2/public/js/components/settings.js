/**
 * Settings (web.2 / TailAdmin UI).
 * Dynamic controller configuration editor, connection addresses and appearance.
 */
const SettingsComponent = (() => {
  'use strict';
  const { $, escapeHtml, titleCase } = Utils;

  let configData = null;

  const GROUPS = [
    { name: 'General', match: ['mount_type', 'mount_orientation', 'equatorial_tracking_velocity_mode', 'tracking_mode'] },
    { name: 'Location', match: ['latitude', 'longitude', 'altitude'] },
    { name: 'Mount motion', match: ['max_slew_rate', 'max_tracking_rate', 'slew_acceleration', 'tracking_acceleration', 'park_position', 'position_tolerance', 'rate_tolerance'] },
    { name: 'Limits & meridian', match: ['soft_limit', 'meridian_flip'] },
    { name: 'Encoders', match: ['use_encoders', 'encoders_absolute', 'encoder_resolution_config'] },
    { name: 'Atmosphere & defaults', match: ['enable_refraction_correction', 'default_temperature', 'default_pressure', 'default_humidity'] },
    { name: 'Tracking & field rotation', match: ['tracking_', 'field_rotation_', 'auto_track_', 'split_tracking_loop'] },
    { name: 'TPOINT', match: ['tpoint_'] },
    { name: 'Kalman filter', match: ['kalman_', 'process_noise', 'measurement_noise'] },
    { name: 'HA axis parameters', match: ['ha_axis_params', 'canopen_position_counts_per_degree', 'canopen_velocity_counts_per_deg_s'] },
    { name: 'Dec axis parameters', match: ['dec_axis_params'] },
    { name: 'CANopen', match: ['canopen_'] },
    { name: 'HAL & real-time', match: ['io_', 'pdo_', 'sdo_', 'servo_init_', 'telemetry_', 'safety_check_', 'calc_update_hz'] },
    { name: 'Network', match: ['grpc_', 'network_', 'controller', 'database', 'controller_poll_ms'] },
    { name: 'Logging', match: ['log_', 'tracking_log_'] },
    { name: 'Guider', match: ['guider_'] },
    { name: 'Telescope', match: ['focal_length', 'aperture', 'tube_length', 'camera_model', 'pixel_size', 'sensor_'] },
    { name: 'External services', match: ['dome', 'derotator', 'weather', 'power', 'sequencer'] },
  ];

  function groupFor(key) {
    for (const g of GROUPS) {
      if (g.match.some((m) => key === m || key.startsWith(m))) return g.name;
    }
    return 'Advanced';
  }

  function renderField(key, value) {
    const label = escapeHtml(titleCase(key));
    const id = `cfg-${key}`;
    if (typeof value === 'boolean') {
      return `<div class="ta-field config-field" data-key="${key}">
        <label class="ta-check"><input type="checkbox" id="${id}" data-cfg-type="boolean" ${value ? 'checked' : ''}> <span>${label}</span></label>
      </div>`;
    }
    if (typeof value === 'number') {
      return `<div class="ta-field config-field" data-key="${key}">
        <label for="${id}">${label}</label>
        <input type="number" id="${id}" class="ta-input" data-cfg-type="number" step="any" value="${value}">
      </div>`;
    }
    if (value !== null && typeof value === 'object') {
      return `<div class="ta-field config-field" data-key="${key}">
        <label for="${id}">${label} <span class="muted small">(JSON)</span></label>
        <textarea id="${id}" class="ta-textarea mono" data-cfg-type="json" rows="3">${escapeHtml(JSON.stringify(value, null, 2))}</textarea>
      </div>`;
    }
    return `<div class="ta-field config-field" data-key="${key}">
      <label for="${id}">${label}</label>
      <input type="text" id="${id}" class="ta-input" data-cfg-type="string" value="${escapeHtml(value == null ? '' : value)}">
    </div>`;
  }

  function loadConfig() {
    const container = $('#config-content');
    if (container) container.innerHTML = '<div class="status-placeholder">Loading configuration…</div>';
    Api.getConfig().then((cfg) => {
      configData = cfg || {};
      renderConfig();
    }).catch((err) => {
      if (container) container.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
    });
  }

  function renderConfig() {
    const container = $('#config-content');
    if (!container) return;
    const groups = new Map();
    GROUPS.forEach((g) => groups.set(g.name, []));
    groups.set('Advanced', []);

    Object.keys(configData).forEach((key) => {
      groups.get(groupFor(key)).push([key, configData[key]]);
    });

    let html = '';
    groups.forEach((entries, name) => {
      if (!entries.length) return;
      const body = entries.map(([k, v]) => renderField(k, v)).join('');
      html += `<details class="ta-details" open><summary>${escapeHtml(name)} <span class="muted small">(${entries.length})</span></summary>
        <div class="ta-details-body"><div class="ta-form-grid">${body}</div></div></details>`;
    });
    container.innerHTML = html || '<div class="ta-empty">No configuration returned.</div>';
    applyFilter();
  }

  function collectConfig() {
    const out = {};
    document.querySelectorAll('#config-content [data-cfg-type]').forEach((el) => {
      const key = el.id.replace(/^cfg-/, '');
      const type = el.dataset.cfgType;
      if (type === 'boolean') out[key] = !!el.checked;
      else if (type === 'number') out[key] = Number(el.value);
      else if (type === 'json') {
        try { out[key] = JSON.parse(el.value); } catch (_) { out[key] = configData[key]; }
      } else out[key] = el.value;
    });
    return out;
  }

  function saveConfig() {
    const payload = collectConfig();
    Api.updateConfig(payload).then(() => {
      App.showToast('Configuration saved.', 'success');
      configData = { ...configData, ...payload };
    }).catch((err) => App.showToast(err.message, 'error'));
  }

  function applyFilter() {
    const q = ($('#config-search')?.value || '').trim().toLowerCase();
    document.querySelectorAll('#config-content details').forEach((group) => {
      let visible = 0;
      group.querySelectorAll('.config-field').forEach((field) => {
        const key = (field.dataset.key || '').toLowerCase();
        const show = !q || key.includes(q);
        field.style.display = show ? '' : 'none';
        if (show) visible++;
      });
      group.style.display = visible ? '' : 'none';
    });
  }

  function loadAddresses() {
    Api.getAddresses().then((data) => {
      const c = data.controller || {};
      const d = data.database || {};
      if ($('#ctrl-address-host')) $('#ctrl-address-host').value = c.host || '';
      if ($('#ctrl-address-port')) $('#ctrl-address-port').value = c.port || 50051;
      if ($('#db-address-host')) $('#db-address-host').value = d.host || '';
      if ($('#db-address-port')) $('#db-address-port').value = d.port || 50052;
    }).catch((err) => {
      const st = $('#address-status');
      if (st) st.textContent = err.message;
    });
  }

  function bindAddresses() {
    $('#settings-address-form')?.addEventListener('submit', async (e) => {
      e.preventDefault();
      const status = $('#address-status');
      const payload = {
        controller: {
          host: $('#ctrl-address-host').value.trim(),
          port: Number($('#ctrl-address-port').value),
        },
        database: {
          host: $('#db-address-host').value.trim(),
          port: Number($('#db-address-port').value),
        },
      };
      try {
        const res = await Api.setAddresses(payload);
        if (status) status.textContent = res.message || 'Reconnected.';
        App.showToast(res.message || 'Reconnected.', 'success');
      } catch (err) {
        if (status) status.textContent = err.message;
        App.showToast(err.message, 'error');
      }
    });
  }

  function bindAppearance() {
    const themeSel = $('#theme-select');
    if (themeSel) {
      themeSel.value = App.getTheme();
      themeSel.addEventListener('change', () => App.setTheme(themeSel.value));
    }

    const fontSlider = $('#font-scale-slider');
    const fontVal = $('#font-scale-value');
    if (fontSlider) {
      const saved = Number(localStorage.getItem('astro-font-scale')) || 1;
      fontSlider.value = saved;
      if (fontVal) fontVal.textContent = `${Math.round(saved * 100)}%`;
      fontSlider.addEventListener('input', () => {
        const v = Number(fontSlider.value);
        if (fontVal) fontVal.textContent = `${Math.round(v * 100)}%`;
        App.setFontScale(v);
      });
    }

    const iconSlider = $('#icon-scale-slider');
    const iconVal = $('#icon-scale-value');
    if (iconSlider) {
      const saved = Number(localStorage.getItem('astro-icon-scale')) || 1;
      iconSlider.value = saved;
      if (iconVal) iconVal.textContent = `${Math.round(saved * 100)}%`;
      iconSlider.addEventListener('input', () => {
        const v = Number(iconSlider.value);
        if (iconVal) iconVal.textContent = `${Math.round(v * 100)}%`;
        App.setIconScale(v);
      });
    }

    $('#btn-lang-en')?.addEventListener('click', () => I18n.setLang('en'));
    $('#btn-lang-pl')?.addEventListener('click', () => I18n.setLang('pl'));

    $('#tab-layout-toggle')?.addEventListener('change', (e) => App.setSidebarLayout(e.target.checked));
    $('#mobile-toggle')?.addEventListener('change', (e) => App.setMobileMode(e.target.checked));
  }

  function bindConfigActions() {
    $('#config-search')?.addEventListener('input', Utils.debounce(applyFilter, 150));
    $('#btn-save-config')?.addEventListener('click', saveConfig);
    $('#btn-export-config')?.addEventListener('click', () => {
      Utils.downloadJson(`mount-config-${new Date().toISOString().replace(/[:.]/g, '-')}.json`, collectConfig());
    });
    $('#btn-import-config')?.addEventListener('click', () => $('#config-import-file')?.click());
    $('#config-import-file')?.addEventListener('change', async (e) => {
      const file = e.target.files && e.target.files[0];
      if (!file) return;
      try {
        const text = await file.text();
        const data = JSON.parse(text);
        await Api.updateConfig(data);
        App.showToast('Configuration imported.', 'success');
        loadConfig();
      } catch (err) {
        App.showToast(`Import failed: ${err.message}`, 'error');
      }
      e.target.value = '';
    });
    $('#btn-reset-config')?.addEventListener('click', async () => {
      if (!window.confirm('Reset all configuration to factory defaults?')) return;
      try {
        await Api.resetConfig();
        App.showToast('Configuration reset.', 'success');
        loadConfig();
      } catch (err) {
        App.showToast(err.message, 'error');
      }
    });
  }

  function init() {
    bindAddresses();
    bindAppearance();
    bindConfigActions();
    document.addEventListener('ui:tab', (e) => {
      if (e.detail === 'settings') {
        if (!configData) loadConfig();
        loadAddresses();
      }
    });
  }

  return { init, loadConfig, loadAddresses, refresh: loadConfig };
})();
