/**
 * PEC (Periodic Error Correction) Panel Component
 *
 * Displays PEC status and controls in the unified card-based style.
 */
const PECComponent = (() => {
  'use strict';

  function render() {
    return `
      <div class="pec-dashboard">
        <div class="sensor-grid">
          <div class="sensor-card">
            <span class="sensor-label">Status</span>
            <span class="sensor-value" id="pec-enabled">Disabled</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Trained</span>
            <span class="sensor-value" id="pec-trained">No</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Peak Error</span>
            <span class="sensor-value" id="pec-peak">--"</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">RMS Error</span>
            <span class="sensor-value" id="pec-rms">--"</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Harmonics</span>
            <span class="sensor-value" id="pec-harmonics">--</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Phase</span>
            <span class="sensor-value" id="pec-phase">0°</span>
          </div>
        </div>

        <div class="control-form" style="margin-top:12px;">
          <label class="checkbox-label" style="gap:8px; font-size:0.9rem;">
            <input type="checkbox" id="pec-toggle" onchange="PECComponent.toggle()">
            Enable PEC Correction
          </label>
        </div>

        <h3 style="margin:16px 0 8px; font-size:0.9rem; color:var(--color-text-secondary);">Training Configuration</h3>
        <div class="control-form">
          <div class="form-row">
            <div class="form-group">
              <label for="pec-worm-cycle" class="form-label">Worm Cycle (s)</label>
              <input type="number" id="pec-worm-cycle" class="form-input" value="638" min="10" max="3600">
            </div>
            <div class="form-group">
              <label for="pec-harmonics-count" class="form-label">Harmonics</label>
              <input type="number" id="pec-harmonics-count" class="form-input" value="8" min="1" max="20">
            </div>
            <div class="form-group">
              <label for="pec-duration" class="form-label">Duration (cycles)</label>
              <input type="number" id="pec-duration" class="form-input" value="3" min="1" max="10">
            </div>
          </div>
          <div class="form-row" style="gap:8px;">
            <button id="pec-start-btn" class="btn btn-primary" onclick="PECComponent.startTraining()">▶ Start Training</button>
            <button id="pec-stop-btn" class="btn btn-danger" onclick="PECComponent.stopTraining()">⏹ Stop Training</button>
          </div>
          <div class="progress-bar" style="margin-top:8px;">
            <div id="pec-progress" style="width:0%; height:100%; background:var(--color-primary); border-radius:4px; transition:width 0.3s ease;"></div>
          </div>
          <div id="pec-message" style="margin-top:6px; font-size:0.85rem; min-height:1.2em; color:var(--color-text-secondary);"></div>
        </div>

        <h3 style="margin:16px 0 8px; font-size:0.9rem; color:var(--color-text-secondary);">Data Management</h3>
        <div class="action-grid" style="grid-template-columns:1fr 1fr;">
          <button id="pec-save-btn" class="btn btn-secondary" onclick="PECComponent.save()">💾 Save PEC Data</button>
          <button id="pec-load-btn" class="btn btn-secondary" onclick="PECComponent.load()">📂 Load PEC Data</button>
        </div>

        <div id="pec-chart" class="chart-placeholder" style="margin-top:16px; padding:20px; text-align:center; color:var(--color-text-muted); border:1px dashed var(--color-border); border-radius:8px;">
          Harmonics chart will appear here
        </div>
      </div>`;
  }

  function setMessage(text, isError) {
    const el = document.getElementById('pec-message');
    if (!el) return;
    el.textContent = text || '';
    el.style.color = isError ? 'var(--color-danger, #ef5350)' : 'var(--color-text-secondary)';
  }

  function setProgress(percent) {
    const el = document.getElementById('pec-progress');
    if (!el) return;
    const clamped = Math.max(0, Math.min(100, Number(percent) || 0));
    el.style.width = clamped + '%';
  }

  function setTrainingBusy(busy) {
    ['pec-start-btn', 'pec-save-btn', 'pec-load-btn'].forEach((id) => {
      const el = document.getElementById(id);
      if (el) el.disabled = !!busy;
    });
  }

  function hideUnavailable() {
    const banner = document.getElementById('panel-pec-unavailable');
    if (banner && banner.parentNode) banner.parentNode.removeChild(banner);
  }

  async function toggle() {
    const toggleEl = document.getElementById('pec-toggle');
    if (!toggleEl) return;
    const enabled = !!toggleEl.checked;
    setMessage(enabled ? 'Enabling PEC...' : 'Disabling PEC...', false);
    try {
      await Api.post('/api/pec/enable', { enabled }, { timeout: 10000 });
      await refreshStatus({ keepMessage: true });
      setMessage(enabled ? 'PEC enabled.' : 'PEC disabled.', false);
    } catch (err) {
      toggleEl.checked = !enabled;
      setMessage(`Failed to ${enabled ? 'enable' : 'disable'} PEC: ${err.message}`, true);
      App.showServiceUnavailable('panel-pec', 'PEC service');
    }
  }

  async function startTraining() {
    const worm = parseFloat(document.getElementById('pec-worm-cycle').value);
    const harm = parseInt(document.getElementById('pec-harmonics-count').value, 10);
    const dur = parseInt(document.getElementById('pec-duration').value, 10);
    if (!Number.isFinite(worm) || worm <= 0 ||
        !Number.isFinite(harm) || harm <= 0 ||
        !Number.isFinite(dur) || dur <= 0) {
      setMessage('Invalid training parameters.', true);
      return;
    }

    const body = { worm_cycle_seconds: worm, num_harmonics: harm, duration_cycles: dur };
    setTrainingBusy(true);
    setProgress(0);
    setMessage('Starting PEC training...', false);

    try {
      const response = await fetch('/api/pec/train/start-stream', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json', 'Accept': 'application/x-ndjson' },
        body: JSON.stringify(body),
      });
      if (!response.ok) {
        let text = '';
        try { text = await response.text(); } catch (_) { /* ignore */ }
        let msg = `HTTP ${response.status}`;
        try {
          const parsed = JSON.parse(text);
          msg = parsed.details
            ? `${parsed.error || 'Request failed'}: ${parsed.details}`
            : (parsed.error || msg);
        } catch (_) {
          if (text) msg = text.slice(0, 200);
        }
        throw new Error(msg);
      }

      if (!response.body || typeof response.body.getReader !== 'function') {
        const data = await Api.post('/api/pec/train/start', body, { timeout: 300000 });
        setProgress(100);
        setMessage(data && data.message ? data.message : 'PEC training complete.', false);
        await refreshStatus({ keepMessage: true });
        return;
      }

      const reader = response.body.getReader();
      const decoder = new TextDecoder();
      let buffer = '';
      let completed = false;

      while (true) {
        const { value, done } = await reader.read();
        if (done) break;
        buffer += decoder.decode(value, { stream: true });

        let newlineIndex;
        while ((newlineIndex = buffer.indexOf('\n')) >= 0) {
          const line = buffer.slice(0, newlineIndex).trim();
          buffer = buffer.slice(newlineIndex + 1);
          if (!line) continue;

          let msg;
          try { msg = JSON.parse(line); } catch (_) { continue; }

          if (msg.error) {
            const errMsg = msg.details ? `${msg.error}: ${msg.details}` : msg.error;
            throw new Error(errMsg);
          }
          if (typeof msg.progress_percent === 'number') {
            setProgress(msg.progress_percent);
            const errorText = typeof msg.current_error_arcsec === 'number'
              ? ` Current error: ${msg.current_error_arcsec.toFixed(2)}"`
              : '';
            setMessage(`Training... ${msg.progress_percent.toFixed(0)}%${errorText}`, false);
          }
          if (msg.status === 'complete') {
            completed = true;
            setProgress(100);
            const peakText = typeof msg.peak_error_arcsec === 'number'
              ? ` Peak: ${msg.peak_error_arcsec.toFixed(1)}"`
              : '';
            const rmsText = typeof msg.rms_error_arcsec === 'number'
              ? ` RMS: ${msg.rms_error_arcsec.toFixed(1)}"`
              : '';
            setMessage(`PEC training complete.${peakText}${rmsText}`, false);
          }
        }
      }

      if (!completed) setMessage('PEC training finished.', false);
      await refreshStatus({ keepMessage: true });
    } catch (err) {
      setProgress(0);
      setMessage(`PEC training failed: ${err.message}`, true);
      App.showServiceUnavailable('panel-pec', 'PEC service');
    } finally {
      setTrainingBusy(false);
    }
  }

  async function stopTraining() {
    setMessage('Stopping PEC training...', false);
    try {
      await Api.post('/api/pec/train/stop', {}, { timeout: 10000 });
      setProgress(0);
      setMessage('PEC training stopped.', false);
      await refreshStatus({ keepMessage: true });
    } catch (err) {
      setMessage(`Failed to stop PEC training: ${err.message}`, true);
      App.showServiceUnavailable('panel-pec', 'PEC service');
    }
  }

  async function save() {
    setMessage('Saving PEC data...', false);
    try {
      await Api.post('/api/pec/save', {}, { timeout: 10000 });
      setMessage('PEC data saved.', false);
    } catch (err) {
      setMessage(`Failed to save PEC data: ${err.message}`, true);
      App.showServiceUnavailable('panel-pec', 'PEC service');
    }
  }

  async function load() {
    setMessage('Loading PEC data...', false);
    try {
      await Api.post('/api/pec/load', {}, { timeout: 10000 });
      await refreshStatus({ keepMessage: true });
      setMessage('PEC data loaded.', false);
    } catch (err) {
      setMessage(`Failed to load PEC data: ${err.message}`, true);
      App.showServiceUnavailable('panel-pec', 'PEC service');
    }
  }

  async function refreshStatus(options = {}) {
    try {
      const data = await Api.get('/api/pec/status', { timeout: 10000 });
      hideUnavailable();
      document.getElementById('pec-enabled').textContent = data.enabled ? 'Enabled' : 'Disabled';
      document.getElementById('pec-trained').textContent = data.trained ? 'Yes' : 'No';
      document.getElementById('pec-peak').textContent = data.peak_error_arcsec ? data.peak_error_arcsec.toFixed(1) + '"' : '--"';
      document.getElementById('pec-rms').textContent = data.rms_error_arcsec ? data.rms_error_arcsec.toFixed(1) + '"' : '--"';
      document.getElementById('pec-harmonics').textContent = data.num_harmonics || '--';
      document.getElementById('pec-phase').textContent = (data.current_phase_deg || 0).toFixed(1) + '°';
      const toggle = document.getElementById('pec-toggle');
      if (toggle) toggle.checked = !!data.enabled;
    } catch (err) {
      if (!options.keepMessage) {
        setMessage(`PEC status unavailable: ${err.message}`, true);
      }
      App.showServiceUnavailable('panel-pec', 'PEC service');
    }
  }

  return { render, toggle, startTraining, stopTraining, save, load, refreshStatus };
})();
