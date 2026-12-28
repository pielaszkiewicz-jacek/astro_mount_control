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

        <h3 style="margin:16px 0 8px; font-size:0.9rem; color:var(--color-text-secondary);">Continuous Measurement</h3>
        <div class="control-form">
          <div class="form-row">
            <div class="form-group">
              <label for="pec-sample-rate" class="form-label">Sample Rate (Hz)</label>
              <input type="number" id="pec-sample-rate" class="form-input" value="10" min="1" max="1000">
            </div>
          </div>
          <div class="form-row" style="gap:8px;">
            <button id="pec-cont-start-btn" class="btn btn-primary" onclick="PECComponent.startContinuous()">▶ Start Continuous</button>
            <button id="pec-cont-stop-btn" class="btn btn-danger" onclick="PECComponent.stopContinuous()">⏹ Stop Continuous</button>
          </div>
          <div class="progress-bar" style="margin-top:8px;">
            <div id="pec-cont-progress" style="width:0%; height:100%; background:var(--color-primary); border-radius:4px; transition:width 0.3s ease;"></div>
          </div>
          <div id="pec-cont-message" style="margin-top:6px; font-size:0.85rem; min-height:1.2em; color:var(--color-text-secondary);">Idle — start continuous measurement.</div>
        </div>

        <h3 style="margin:16px 0 8px; font-size:0.9rem; color:var(--color-text-secondary);">Data Management</h3>
        <div class="action-grid" style="grid-template-columns:1fr 1fr;">
          <button id="pec-save-btn" class="btn btn-secondary" onclick="PECComponent.save()">💾 Save PEC Data</button>
          <button id="pec-load-btn" class="btn btn-secondary" onclick="PECComponent.load()">📂 Load PEC Data</button>
        </div>

        <h3 style="margin:16px 0 8px; font-size:0.9rem; color:var(--color-text-secondary);">Charts</h3>
        <div id="pec-chart" class="pec-charts" style="display:flex; flex-direction:column; gap:12px;">
          <div>
            <div style="font-size:0.8rem; color:var(--color-text-secondary); margin-bottom:4px;">Training error (live) [arcsec]</div>
            <canvas id="pec-train-canvas" style="display:none; width:100%; height:160px; border:1px solid var(--color-border); border-radius:8px;"></canvas>
            <div id="pec-train-empty" class="status-placeholder">Start training to see the error live</div>
          </div>
          <div>
            <div style="font-size:0.8rem; color:var(--color-text-secondary); margin-bottom:4px;">Residual PE over worm cycle [arcsec]</div>
            <canvas id="pec-pe-canvas" style="display:none; width:100%; height:160px; border:1px solid var(--color-border); border-radius:8px;"></canvas>
            <div id="pec-pe-empty" class="status-placeholder">No PEC data — run training or load saved data</div>
          </div>
          <div>
            <div style="font-size:0.8rem; color:var(--color-text-secondary); margin-bottom:4px;">Harmonic amplitudes [arcsec]</div>
            <canvas id="pec-harmonics-canvas" style="display:none; width:100%; height:160px; border:1px solid var(--color-border); border-radius:8px;"></canvas>
            <div id="pec-harmonics-empty" class="status-placeholder">No harmonics</div>
          </div>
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

  // ─── Charts ──────────────────────────────────────────────────────────────
  // Three canvases are drawn imperatively (no chart library):
  //   pec-train-canvas      live current_error_arcsec samples of a training run
  //   pec-pe-canvas         residual PE samples over one worm cycle (from status)
  //   pec-harmonics-canvas  extracted harmonic amplitudes (bar chart, from status)
  let _trainSamples = [];   // live samples collected while the stream is open
  let _statusData = null;   // last /api/pec/status payload
  let _continuousMeasuring = false;  // continuous session running (drives button state)

  function chartPalette() {
    const night = document.body.classList.contains('red-theme');
    if (night) {
      return {
        bg: '#120303',
        grid: 'rgba(255,90,90,0.10)',
        label: '#b37373',
        line: '#ff5c5c',
        bar: '#ff9e5c',
      };
    }
    return {
      bg: 'rgba(127,127,127,0.05)',
      grid: 'rgba(127,127,127,0.20)',
      label: '#888888',
      line: '#4fc3f7',
      bar: '#81c784',
    };
  }

  // Size the canvas for its CSS box * devicePixelRatio and return a context in
  // CSS pixels.  Returns null when the canvas has no layout box (hidden tab) —
  // drawing then is skipped instead of shrinking the internal resolution.
  function prepareCanvas(canvas) {
    if (!canvas) return null;
    const ctx = canvas.getContext('2d');
    if (!ctx) return null;
    const dpr = window.devicePixelRatio || 1;
    const rect = canvas.getBoundingClientRect();
    const w = rect.width;
    const h = rect.height;
    if (w <= 0 || h <= 0) return null;
    canvas.width = Math.round(w * dpr);
    canvas.height = Math.round(h * dpr);
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    return { ctx, w, h };
  }

  function drawLineSeries(canvas, values) {
    const prep = prepareCanvas(canvas);
    if (!prep) return;
    const { ctx, w, h } = prep;
    const pal = chartPalette();
    ctx.clearRect(0, 0, w, h);
    ctx.fillStyle = pal.bg;
    ctx.fillRect(0, 0, w, h);

    const vals = (values || []).filter((v) => typeof v === 'number' && Number.isFinite(v));
    const margin = { left: 44, right: 10, top: 8, bottom: 16 };
    const plotW = Math.max(1, w - margin.left - margin.right);
    const plotH = Math.max(1, h - margin.top - margin.bottom);

    let vmin = vals.length ? Math.min.apply(null, vals) : -1;
    let vmax = vals.length ? Math.max.apply(null, vals) : 1;
    if (vmax - vmin < 1e-6) { vmin -= 1; vmax += 1; }
    const pad = (vmax - vmin) * 0.1;
    vmin -= pad;
    vmax += pad;

    ctx.font = '9px monospace';
    ctx.textAlign = 'right';
    for (let g = 0; g <= 4; ++g) {
      const y = margin.top + plotH * (1 - g / 4);
      ctx.strokeStyle = pal.grid;
      ctx.lineWidth = 0.5;
      ctx.beginPath();
      ctx.moveTo(margin.left, y);
      ctx.lineTo(margin.left + plotW, y);
      ctx.stroke();
      ctx.fillStyle = pal.label;
      ctx.fillText((vmin + (vmax - vmin) * g / 4).toFixed(1), margin.left - 4, y + 3);
    }
    for (let g = 0; g <= 4; ++g) {
      const x = margin.left + plotW * g / 4;
      ctx.strokeStyle = pal.grid;
      ctx.lineWidth = 0.5;
      ctx.beginPath();
      ctx.moveTo(x, margin.top);
      ctx.lineTo(x, margin.top + plotH);
      ctx.stroke();
    }

    if (vals.length < 2) return;
    ctx.strokeStyle = pal.line;
    ctx.lineWidth = 1.5;
    ctx.lineJoin = 'round';
    ctx.beginPath();
    vals.forEach((v, i) => {
      const x = margin.left + plotW * i / (vals.length - 1);
      const y = margin.top + plotH * (1 - (v - vmin) / (vmax - vmin));
      if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
    });
    ctx.stroke();
  }

  function drawBarSeries(canvas, values) {
    const prep = prepareCanvas(canvas);
    if (!prep) return;
    const { ctx, w, h } = prep;
    const pal = chartPalette();
    ctx.clearRect(0, 0, w, h);
    ctx.fillStyle = pal.bg;
    ctx.fillRect(0, 0, w, h);

    const vals = (values || []).filter((v) => typeof v === 'number' && Number.isFinite(v));
    const margin = { left: 44, right: 10, top: 8, bottom: 20 };
    const plotW = Math.max(1, w - margin.left - margin.right);
    const plotH = Math.max(1, h - margin.top - margin.bottom);
    const vmax = vals.length ? Math.max.apply(null, vals) : 1;
    const top = (vmax > 0 ? vmax : 1) * 1.1;

    ctx.font = '9px monospace';
    ctx.textAlign = 'right';
    for (let g = 0; g <= 4; ++g) {
      const y = margin.top + plotH * (1 - g / 4);
      ctx.strokeStyle = pal.grid;
      ctx.lineWidth = 0.5;
      ctx.beginPath();
      ctx.moveTo(margin.left, y);
      ctx.lineTo(margin.left + plotW, y);
      ctx.stroke();
      ctx.fillStyle = pal.label;
      ctx.fillText((top * g / 4).toFixed(1), margin.left - 4, y + 3);
    }

    if (vals.length === 0) return;
    const slot = plotW / vals.length;
    const barW = Math.max(2, slot * 0.7);
    vals.forEach((v, i) => {
      const x = margin.left + slot * i + (slot - barW) / 2;
      const bh = plotH * Math.max(0, v) / top;
      ctx.fillStyle = pal.bar;
      ctx.fillRect(x, margin.top + plotH - bh, barW, bh);
      ctx.fillStyle = pal.label;
      ctx.textAlign = 'center';
      ctx.fillText(String(i + 1), x + barW / 2, margin.top + plotH + 12);
    });
  }

  // Show/hide a canvas + its placeholder, then draw when visible.
  function setChartVisible(canvasId, emptyId, visible, drawFn) {
    const canvas = document.getElementById(canvasId);
    const empty = document.getElementById(emptyId);
    if (canvas) canvas.style.display = visible ? 'block' : 'none';
    if (empty) empty.style.display = visible ? 'none' : '';
    if (visible && canvas && drawFn) drawFn(canvas);
  }

  function updateTrainChart() {
    const has = _trainSamples.length > 0;
    setChartVisible('pec-train-canvas', 'pec-train-empty', has,
      (canvas) => drawLineSeries(canvas, _trainSamples));
  }

  function updatePECCharts(data) {
    if (data) _statusData = data;
    const d = _statusData || {};
    const samples = Array.isArray(d.error_samples) ? d.error_samples : [];
    const amps = Array.isArray(d.harmonic_amplitudes) ? d.harmonic_amplitudes : [];
    setChartVisible('pec-pe-canvas', 'pec-pe-empty', samples.length > 0,
      (canvas) => drawLineSeries(canvas, samples));
    setChartVisible('pec-harmonics-canvas', 'pec-harmonics-empty', amps.length > 0,
      (canvas) => drawBarSeries(canvas, amps));
    updateTrainChart();
  }

  async function toggle() {
    const toggleEl = document.getElementById('pec-toggle');
    if (!toggleEl) return;
    const enabled = !!toggleEl.checked;
    // The checkbox is labelled "Enable PEC Correction": it must toggle the
    // apply_correction flag (SetPECCorrectionEnabled), which is what actually
    // gates the correction in the tracking loop — not the model 'enabled' flag
    // (SetPECEnabled), which stays on from the config.
    setMessage(enabled ? 'Enabling PEC correction...' : 'Disabling PEC correction...', false);
    try {
      await Api.post('/api/pec/correction', { enabled }, { timeout: 10000 });
      await refreshStatus({ keepMessage: true });
      setMessage(enabled ? 'PEC correction enabled.' : 'PEC correction disabled.', false);
    } catch (err) {
      toggleEl.checked = !enabled;
      setMessage(`Failed to ${enabled ? 'enable' : 'disable'} PEC correction: ${err.message}`, true);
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
    // Reset the live error chart for the new training run.
    _trainSamples = [];
    updateTrainChart();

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
          // Live error chart: collect the PE samples streamed by the training.
          if (typeof msg.current_error_arcsec === 'number') {
            _trainSamples.push(msg.current_error_arcsec);
            if (_trainSamples.length > 1000) _trainSamples.shift();
            updateTrainChart();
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

  function setContinuousMessage(text, isError) {
    const el = document.getElementById('pec-cont-message');
    if (!el) return;
    el.textContent = text || '';
    el.style.color = isError ? 'var(--color-danger, #ef5350)' : 'var(--color-text-secondary)';
  }

  function setContinuousProgress(percent) {
    const el = document.getElementById('pec-cont-progress');
    if (!el) return;
    const clamped = Math.max(0, Math.min(100, Number(percent) || 0));
    el.style.width = clamped + '%';
  }

  function renderContinuousState(data, options) {
    const measuring = !!data.continuous_measuring;
    _continuousMeasuring = measuring;
    // Disable Start while a session is running (and vice versa) so the UI
    // cannot trigger the backend ALREADY_EXISTS error.
    const startBtn = document.getElementById('pec-cont-start-btn');
    const stopBtn = document.getElementById('pec-cont-stop-btn');
    if (startBtn) startBtn.disabled = measuring;
    if (stopBtn) stopBtn.disabled = !measuring;
    const cycles = Number(data.measured_cycles) || 0;
    const total = Number(data.total_cycles) || 0;
    const pct = Number(data.progress_percent) || 0;
    setContinuousProgress(measuring || pct > 0 ? pct : 0);
    // Feed the live "Training error" chart from the continuous measurement
    // samples (the poll returns the latest current_error_arcsec value).
    if (measuring && typeof data.current_error_arcsec === 'number' &&
        Number.isFinite(data.current_error_arcsec)) {
      _trainSamples.push(data.current_error_arcsec);
      if (_trainSamples.length > 1000) _trainSamples.shift();
      updateTrainChart();
    }
    const contMsg = document.getElementById('pec-cont-message');
    if (contMsg && !options.keepMessage) {
      if (measuring) {
        contMsg.textContent = `Measuring: ${cycles}/${total} cycles (${pct.toFixed(0)}%)`;
        contMsg.style.color = 'var(--color-text-secondary)';
      } else if (pct >= 100) {
        contMsg.textContent = 'Idle — measurement complete.';
        contMsg.style.color = 'var(--color-text-secondary)';
      } else {
        contMsg.textContent = 'Idle — start continuous measurement.';
        contMsg.style.color = 'var(--color-text-secondary)';
      }
    }
  }

  async function startContinuous() {
    if (_continuousMeasuring) {
      setContinuousMessage('Continuous measurement is already running.', false);
      return;
    }
    const worm = parseFloat(document.getElementById('pec-worm-cycle').value);
    const harm = parseInt(document.getElementById('pec-harmonics-count').value, 10);
    const dur = parseInt(document.getElementById('pec-duration').value, 10);
    const rate = parseFloat(document.getElementById('pec-sample-rate').value);
    if (!Number.isFinite(worm) || worm <= 0 ||
        !Number.isFinite(harm) || harm <= 0 ||
        !Number.isFinite(dur) || dur <= 0 ||
        !Number.isFinite(rate) || rate <= 0) {
      setContinuousMessage('Invalid measurement parameters.', true);
      return;
    }
    // Reset the live error chart for the new continuous measurement run.
    _trainSamples = [];
    updateTrainChart();
    setContinuousMessage('Starting continuous PEC measurement...', false);
    setContinuousProgress(0);
    try {
      await Api.post('/api/pec/continuous/start', {
        worm_cycle_seconds: worm,
        num_harmonics: harm,
        sample_rate_hz: rate,
        duration_cycles: dur,
      }, { timeout: 10000 });
      setContinuousMessage('Continuous measurement running.', false);
      await refreshStatus({ keepMessage: true });
    } catch (err) {
      setContinuousMessage(`Failed to start continuous PEC: ${err.message}`, true);
      App.showServiceUnavailable('panel-pec', 'PEC service');
    }
  }

  async function stopContinuous() {
    setContinuousMessage('Stopping continuous PEC measurement...', false);
    try {
      await Api.post('/api/pec/continuous/stop', {}, { timeout: 10000 });
      setContinuousProgress(100);
      setContinuousMessage('Continuous measurement stopped — model computed.', false);
      await refreshStatus({ keepMessage: true });
    } catch (err) {
      setContinuousMessage(`Failed to stop continuous PEC: ${err.message}`, true);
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
      if (toggle) toggle.checked = !!data.apply_correction;
      // Continuous measurement state (progress polled by the global poll).
      renderContinuousState(data, options);
      // Draw the spectrum / residual-PE charts from the status payload.
      updatePECCharts(data);
    } catch (err) {
      if (!options.keepMessage) {
        setMessage(`PEC status unavailable: ${err.message}`, true);
      }
      App.showServiceUnavailable('panel-pec', 'PEC service');
    }
  }

  return { render, toggle, startTraining, stopTraining, startContinuous, stopContinuous, save, load, refreshStatus };
})();
