/**
 * Astronomical Mount Controller - Mount Status Component
 *
 * Renders the mount status card with real-time state information.
 * This is a framework component — extend with additional data displays
 * by adding new render functions and calling them in render().
 */

const MountStatusComponent = (() => {
  'use strict';

  const { $, formatNumber, formatRA, formatDec, formatAngleDeg } = Utils;

  // Cache for database object details (keyed by object name)
  let _dbObjectCache = {};
  let _lastTrackedName = null;

  // ─── Velocity Chart State ──────────────────────────────────────────────
  // The chart is a view of the controller's in-memory status-derived history.
  // The controller samples its status (default 1 Hz) and retains the last N
  // minutes; the UI fetches that range instead of accumulating its own buffer.
  let _velDataAxis1 = [];       // Array of { time: ms, value: number }
  let _velDataAxis2 = [];
  let _chartInitialized = false;
  let _lockedYMin = -1.0;       // Locked Y-axis scale
  let _lockedYMax = 1.0;
  let _velocityHistoryLoaded = false;
  let _velocityHistoryLoading = false;
  let _velocityHistoryLastFetchMs = 0;
  let _velocityHistoryLastSampleMs = 0;
  let _velocityHistoryRetentionMinutes = 10;
  let _velocityHistorySampleIntervalMs = 1000;
  let _velocityHistoryWindowStartMs = 0;
  // Fallback to live status sampling if the controller/proxy does not yet
  // expose the history endpoint (e.g. one component not restarted).
  let _velocityHistoryFallback = false;
  let _velocityHistoryEmptyFetches = 0;
  let _lastLiveSampleMs = 0;
  let _latestLiveRates = { axis1: 0, axis2: 0 };

  /**
   * Initialize the velocity chart canvas and data buffers.
   */
  function initChart() {
    if (_chartInitialized) return;
    _chartInitialized = true;
    _velDataAxis1 = [];
    _velDataAxis2 = [];

    // Moving average toggle — redraw chart on change
    const maToggle = $('#vel-ma-toggle');
    if (maToggle) {
      maToggle.addEventListener('change', () => {
        redrawVelocityChart();
      });
    }
    const maWindow = $('#vel-ma-window');
    if (maWindow) {
      maWindow.addEventListener('change', () => {
        redrawVelocityChart();
      });
    }
    // Smooth toggle — redraw chart on change
    const smoothToggle = $('#vel-smooth-toggle');
    if (smoothToggle) {
      smoothToggle.addEventListener('change', () => {
        redrawVelocityChart();
      });
    }
    // Scale lock toggle — reset locked range when toggled on
    const scaleLock = $('#vel-scale-lock');
    if (scaleLock) {
      scaleLock.addEventListener('change', () => {
        if (scaleLock.checked) {
          // Reset locked range from current data
          _lockedYMin = Infinity;
          _lockedYMax = -Infinity;
          const allData = _velDataAxis1.concat(_velDataAxis2);
          for (const pt of allData) {
            if (pt.value < _lockedYMin) _lockedYMin = pt.value;
            if (pt.value > _lockedYMax) _lockedYMax = pt.value;
          }
          if (_lockedYMax - _lockedYMin < 0.001) { _lockedYMin = -0.1; _lockedYMax = 0.1; }
        }
        redrawVelocityChart();
      });
    }
    bindVelocityChartToggle();
  }

  /**
   * Bind the collapse/expand toggle for the velocity chart card.
   * Clicking the header (outside interactive controls) or the toggle button
   * collapses the card body; expanding it redraws the chart after the CSS
   * max-height transition has settled.
   */
  function bindVelocityChartToggle() {
    const card = $('#card-velocity-chart');
    if (!card) return;
    const toggleBtn = card.querySelector('.card-toggle-btn');
    const header = card.querySelector('.card-header');
    const doToggle = function() {
      const collapsed = card.classList.toggle('card-collapsed');
      if (toggleBtn) toggleBtn.textContent = collapsed ? '+' : '−';
      if (!collapsed) {
        // Canvas may have collapsed to zero size; redraw once expanded.
        setTimeout(redrawVelocityChart, 350);
      }
    };
    if (toggleBtn) {
      toggleBtn.addEventListener('click', function(e) { e.stopPropagation(); doToggle(); });
    }
    if (header) {
      header.addEventListener('click', function(e) {
        if (e.target.closest('button, input, select, a, label')) return;
        doToggle();
      });
    }
  }

  /**
   * Append one live status reading to the chart buffers (fallback mode only).
   */
  function appendLiveVelocitySample(rate1, rate2) {
    if (!_chartInitialized) initChart();
    const now = Date.now();
    if (_lastLiveSampleMs && (now - _lastLiveSampleMs) < 800) return;
    _lastLiveSampleMs = now;
    _velDataAxis1.push({ time: now, value: Number(rate1) || 0 });
    _velDataAxis2.push({ time: now, value: Number(rate2) || 0 });

    const retentionMs = Math.max(1, _velocityHistoryRetentionMinutes || 10) * 60 * 1000;
    const cutoff = now - retentionMs;
    while (_velDataAxis1.length > 0 && _velDataAxis1[0].time < cutoff) _velDataAxis1.shift();
    while (_velDataAxis2.length > 0 && _velDataAxis2[0].time < cutoff) _velDataAxis2.shift();
    renderVelocityChart();
  }

  function enableVelocityHistoryFallback() {
    if (_velocityHistoryFallback) return;
    _velocityHistoryFallback = true;
    _velocityHistoryLoaded = false;
    _velocityHistoryEmptyFetches = 0;
    _velocityHistoryLastSampleMs = 0;
    _velocityHistoryWindowStartMs = 0;
    _lastLiveSampleMs = 0;
    _velDataAxis1 = [];
    _velDataAxis2 = [];
    appendLiveVelocitySample(_latestLiveRates.axis1, _latestLiveRates.axis2);
  }

  /**
   * Fetch the controller-side velocity history and merge new samples into the
   * chart buffers. The first fetch retrieves the entire retained window; later
   * fetches request only the range after the newest sample (incremental).
   * If the endpoint is unavailable the chart falls back to live status samples
   * and periodically retries the history endpoint.
   */
  async function refreshVelocityHistory(force = false) {
    if (!_chartInitialized) initChart();

    const nowMs = Date.now();
    const minIntervalMs = _velocityHistoryFallback ? 5000 : 900;
    if (!force && _velocityHistoryLastFetchMs &&
        (nowMs - _velocityHistoryLastFetchMs) < minIntervalMs) {
      return;
    }
    if (_velocityHistoryLoading) return;
    _velocityHistoryLoading = true;

    try {
      const params = {};
      if (!_velocityHistoryFallback && _velocityHistoryLoaded &&
          _velocityHistoryLastSampleMs > 0) {
        params.start_time = _velocityHistoryLastSampleMs + 1;
      }
      const result = await Api.getVelocityHistory(params);
      const incoming = Array.isArray(result && result.samples) ? result.samples : [];

      _velocityHistoryRetentionMinutes =
        Number(result && result.retention_minutes) || _velocityHistoryRetentionMinutes || 10;
      _velocityHistorySampleIntervalMs =
        Number(result && result.sample_interval_ms) || _velocityHistorySampleIntervalMs || 1000;

      if (_velocityHistoryFallback) {
        if (incoming.length === 0) {
          // Still unavailable/empty — keep live fallback samples.
          return;
        }
        // History recovered: replace live fallback data with controller history.
        _velocityHistoryFallback = false;
        _velocityHistoryLoaded = true;
        _velocityHistoryLastSampleMs = 0;
        _velocityHistoryWindowStartMs = 0;
        _velDataAxis1 = [];
        _velDataAxis2 = [];
      }

      if (!_velocityHistoryLoaded) {
        _velDataAxis1 = [];
        _velDataAxis2 = [];
        _velocityHistoryLoaded = true;
      }

      if (incoming.length === 0 && _velocityHistoryLastSampleMs === 0) {
        _velocityHistoryEmptyFetches += 1;
        if (_velocityHistoryEmptyFetches >= 3) {
          enableVelocityHistoryFallback();
          return;
        }
      } else {
        _velocityHistoryEmptyFetches = 0;
      }

      for (const sample of incoming) {
        const ts = Number(sample.timestamp);
        if (!Number.isFinite(ts) || ts <= _velocityHistoryLastSampleMs) continue;
        _velDataAxis1.push({ time: ts, value: Number(sample.actual_rate_axis1) || 0 });
        _velDataAxis2.push({ time: ts, value: Number(sample.actual_rate_axis2) || 0 });
        _velocityHistoryLastSampleMs = ts;
      }

      const windowStart = Number(result && result.window_start);
      if (Number.isFinite(windowStart) && windowStart > 0) {
        _velocityHistoryWindowStartMs = windowStart;
      }
      const retentionMs = Math.max(1, _velocityHistoryRetentionMinutes) * 60 * 1000;
      const cutoff = _velocityHistoryWindowStartMs > 0
        ? _velocityHistoryWindowStartMs
        : (_velocityHistoryLastSampleMs - retentionMs);
      while (_velDataAxis1.length > 0 && _velDataAxis1[0].time < cutoff) _velDataAxis1.shift();
      while (_velDataAxis2.length > 0 && _velDataAxis2[0].time < cutoff) _velDataAxis2.shift();

      renderVelocityChart();
    } catch (err) {
      console.warn('[VelChart] history fetch error:', err.message);
      enableVelocityHistoryFallback();
    } finally {
      _velocityHistoryLoading = false;
      _velocityHistoryLastFetchMs = Date.now();
    }
  }

  /**
   * Draw the current velocity history buffers onto the chart canvas.
   */
  function renderVelocityChart() {
    const canvas = $('#velocity-canvas');
    const container = $('#velocity-chart-content');
    if (!canvas || !container) return;

    const placeholder = container.querySelector('.status-placeholder');
    if (placeholder) placeholder.style.display = 'none';
    container.classList.remove('empty');
    try {
      drawChart(canvas);
    } catch (e) {
      console.warn('[VelChart] drawChart error:', e.message);
    }
  }

  /**
   * Redraw the velocity chart with existing buffered data.
   * Called when the Status tab becomes visible after being hidden,
   * to restore the chart that was skipped by drawChart's zero-dimension guard.
   */
  function redrawVelocityChart() {
    try {
      const canvas = $('#velocity-canvas');
      const container = $('#velocity-chart-content');
      if (!canvas || !container) return;
      if (_velDataAxis1.length === 0 && _velDataAxis2.length === 0) return;
      const placeholder = container.querySelector('.status-placeholder');
      if (placeholder) placeholder.style.display = 'none';
      container.classList.remove('empty');
      drawChart(canvas);
    } catch (e) {
      console.warn('[VelChart] redrawVelocityChart error:', e.message);
    }
  }

  /**
   * Apply exponential moving average smoothing to a data series.
   * @param {Array<{time: number, value: number}>} data
   * @param {number} alpha - Smoothing factor (0–1, higher = less smoothing)
   * @returns {Array<{time: number, value: number}>} Smoothed data (same timestamps)
   */
  function smoothData(data, alpha) {
    if (!data || data.length < 2) return data;
    const smoothed = [{ time: data[0].time, value: data[0].value }];
    for (let i = 1; i < data.length; i++) {
      const prev = smoothed[i - 1].value;
      const curr = data[i].value;
      smoothed.push({
        time: data[i].time,
        value: alpha * curr + (1 - alpha) * prev
      });
    }
    return smoothed;
  }

  /**
   * Apply simple moving average (SMA) smoothing to a data series.
   * Each point is the arithmetic mean of the last `window` values.
   * @param {Array<{time: number, value: number}>} data
   * @param {number} window - Number of samples in the averaging window
   * @returns {Array<{time: number, value: number}>} Smoothed data (same timestamps)
   */
  function smaData(data, window) {
    if (!data || data.length === 0) return data;
    const w = Math.max(1, Math.min(window, data.length));
    const result = [];
    for (let i = 0; i < data.length; i++) {
      let sum = 0;
      const start = Math.max(0, i - w + 1);
      for (let j = start; j <= i; j++) {
        sum += data[j].value;
      }
      result.push({ time: data[i].time, value: sum / (i - start + 1) });
    }
    return result;
  }

  /**
   * Compute mean and sample standard deviation of a velocity series.
   * @param {Array<{time: number, value: number}>} data
   * @returns {{mean: number, std: number}}
   */
  function computeStats(data) {
    if (!data || data.length === 0) return { mean: 0, std: 0 };
    const n = data.length;
    let sum = 0;
    for (const pt of data) sum += pt.value;
    const mean = sum / n;
    if (n < 2) return { mean, std: 0 };
    let varSum = 0;
    for (const pt of data) {
      const d = pt.value - mean;
      varSum += d * d;
    }
    return { mean, std: Math.sqrt(varSum / (n - 1)) };
  }

  /**
   * Draw the velocity time-series chart on the canvas.
   * @param {HTMLCanvasElement} canvas
   */
  function drawChart(canvas) {
    const ctx = canvas.getContext('2d');
    const dpr = window.devicePixelRatio || 1;

    // Set canvas physical size to match CSS size * DPR
    const rect = canvas.getBoundingClientRect();
    const w = rect.width;
    const h = rect.height;

    // Skip drawing when canvas is not visible (e.g., Status tab hidden).
    // Setting canvas.width/height to 0 permanently shrinks the internal
    // resolution, so future draw calls would still produce blank output
    // even after the tab becomes visible again.
    if (w <= 0 || h <= 0) return;

    canvas.width = w * dpr;
    canvas.height = h * dpr;
    ctx.scale(dpr, dpr);

    // Night-vision red palette when the red theme is active. The chart is
    // drawn imperatively on a canvas, so CSS variables do not reach it — the
    // colours must be switched here explicitly.
    const night = document.body.classList.contains('red-theme');
    const palette = night ? {
      background: '#120303',
      grid: 'rgba(255,90,90,0.07)',
      label: '#b37373',
      labelDim: '#8a5252',
      axis1: '#ff5c5c',
      axis2: '#ff9e5c',
      border: 'rgba(255,120,120,0.22)',
    } : {
      background: '#0f0f1a',
      grid: 'rgba(255,255,255,0.06)',
      label: '#888',
      labelDim: '#666',
      axis1: '#4fc3f7',
      axis2: '#81c784',
      border: 'rgba(255,255,255,0.15)',
    };

    // Chart margins
    const margin = { top: 8, right: 44, bottom: 22, left: 48 };
    const plotW = w - margin.left - margin.right;
    const plotH = h - margin.top - margin.bottom;

    // Smooth data for display (raw data preserved in _velDataAxis*)
    // Pipeline: raw → [SMA] → [EMA] → display
    const maToggle = $('#vel-ma-toggle');
    const maEnabled = maToggle ? maToggle.checked : true;
    const smoothToggle = $('#vel-smooth-toggle');
    const smoothEnabled = smoothToggle ? smoothToggle.checked : true;
    const EMA_ALPHA = 0.35;
    let smoothAxis1, smoothAxis2;

    // Start from raw data
    smoothAxis1 = _velDataAxis1;
    smoothAxis2 = _velDataAxis2;

    // Step 1: Simple Moving Average (if enabled)
    if (maEnabled) {
      const maWindow = parseInt($('#vel-ma-window')?.value) || 5;
      smoothAxis1 = smaData(smoothAxis1, maWindow);
      smoothAxis2 = smaData(smoothAxis2, maWindow);
    }

    // Step 2: Exponential smoothing (if enabled, default ON)
    if (smoothEnabled) {
      smoothAxis1 = smoothData(smoothAxis1, EMA_ALPHA);
      smoothAxis2 = smoothData(smoothAxis2, EMA_ALPHA);
    }

    // Clear
    ctx.clearRect(0, 0, w, h);

    // Background
    ctx.fillStyle = palette.background;
    ctx.fillRect(0, 0, w, h);

    // Compute Y range from smoothed data
    const scaleLock = $('#vel-scale-lock');
    const scaleLocked = scaleLock ? scaleLock.checked : true;
    let yMin, yMax;

    if (scaleLocked) {
      // Update locked range from data (expand only, never shrink)
      const allData = smoothAxis1.concat(smoothAxis2);
      for (const pt of allData) {
        if (pt.value < _lockedYMin) _lockedYMin = pt.value;
        if (pt.value > _lockedYMax) _lockedYMax = pt.value;
      }
      // Ensure minimum range
      if (_lockedYMax - _lockedYMin < 0.001) { _lockedYMin -= 0.1; _lockedYMax += 0.1; }
      yMin = _lockedYMin;
      yMax = _lockedYMax;
    } else {
      // Auto-scale from data (current behavior)
      yMin = Infinity; yMax = -Infinity;
      const allData = smoothAxis1.concat(smoothAxis2);
      for (const pt of allData) {
        if (pt.value < yMin) yMin = pt.value;
        if (pt.value > yMax) yMax = pt.value;
      }
      if (yMax - yMin < 0.001) { yMin -= 0.1; yMax += 0.1; }
      const pad = (yMax - yMin) * 0.1;
      yMin -= pad;
      yMax += pad;
    }
    const yRange = yMax - yMin;

    // Compute X range from timestamps
    const now = Date.now();
    const fallbackWindowMs =
      Math.max(1000, (_velocityHistoryRetentionMinutes || 10) * 60 * 1000);
    const xMin = now - fallbackWindowMs;
    // Use actual data range
    const tMin = smoothAxis1.length > 0 ? smoothAxis1[0].time : xMin;
    const tMax = smoothAxis1.length > 0 ? smoothAxis1[smoothAxis1.length - 1].time : now;
    const xRange = Math.max(tMax - tMin, 1000); // minimum 1 second range

    // Helper: map data space to pixel space
    function xPixel(t) {
      return margin.left + ((t - tMin) / xRange) * plotW;
    }
    function yPixel(v) {
      return margin.top + plotH - ((v - yMin) / (yMax - yMin)) * plotH;
    }

    // ── Grid lines ──
    ctx.strokeStyle = palette.grid;
    ctx.lineWidth = 0.5;
    const yTicks = 5;
    for (let i = 0; i <= yTicks; i++) {
      const y = margin.top + (plotH / yTicks) * i;
      ctx.beginPath();
      ctx.moveTo(margin.left, y);
      ctx.lineTo(margin.left + plotW, y);
      ctx.stroke();
    }

    // ── Y-axis labels ──
    ctx.fillStyle = palette.label;
    ctx.font = '9px monospace';
    ctx.textAlign = 'right';
    for (let i = 0; i <= yTicks; i++) {
      const val = yMax - (yRange / yTicks) * i;
      const y = margin.top + (plotH / yTicks) * i;
      ctx.fillText(val.toFixed(2), margin.left - 4, y + 3);
    }
    // Y-axis unit label
    ctx.fillStyle = palette.labelDim;
    ctx.textAlign = 'center';
    ctx.save();
    ctx.translate(10, margin.top + plotH / 2);
    ctx.rotate(-Math.PI / 2);
    ctx.fillText('°/s', 0, 0);
    ctx.restore();

    // ── X-axis time labels ──
    ctx.fillStyle = palette.label;
    ctx.textAlign = 'center';
    const xTicks = 3;
    for (let i = 0; i <= xTicks; i++) {
      const t = tMin + (xRange / xTicks) * i;
      const x = xPixel(t);
      const d = new Date(t);
      const label = d.getHours().toString().padStart(2, '0') + ':'
                  + d.getMinutes().toString().padStart(2, '0') + ':'
                  + d.getSeconds().toString().padStart(2, '0');
      ctx.fillText(label, x, margin.top + plotH + 14);
    }

    // ── Draw Axis 1 (blue) ──
    if (smoothAxis1.length === 1) {
      // Single point: draw a dot
      ctx.fillStyle = palette.axis1;
      const x = xPixel(smoothAxis1[0].time);
      const y = yPixel(smoothAxis1[0].value);
      ctx.beginPath();
      ctx.arc(x, y, 3, 0, Math.PI * 2);
      ctx.fill();
    } else if (smoothAxis1.length > 1) {
      ctx.strokeStyle = palette.axis1;
      ctx.lineWidth = 1.5;
      ctx.lineJoin = 'round';
      ctx.beginPath();
      for (let i = 0; i < smoothAxis1.length; i++) {
        const x = xPixel(smoothAxis1[i].time);
        const y = yPixel(smoothAxis1[i].value);
        if (i === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      }
      ctx.stroke();
    }

    // ── Draw Axis 2 (green) ──
    if (smoothAxis2.length === 1) {
      ctx.fillStyle = palette.axis2;
      const x = xPixel(smoothAxis2[0].time);
      const y = yPixel(smoothAxis2[0].value);
      ctx.beginPath();
      ctx.arc(x, y, 3, 0, Math.PI * 2);
      ctx.fill();
    } else if (smoothAxis2.length > 1) {
      ctx.strokeStyle = palette.axis2;
      ctx.lineWidth = 1.5;
      ctx.lineJoin = 'round';
      ctx.beginPath();
      for (let i = 0; i < smoothAxis2.length; i++) {
        const x = xPixel(smoothAxis2[i].time);
        const y = yPixel(smoothAxis2[i].value);
        if (i === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      }
      ctx.stroke();
    }

    // ── Standard deviation lines (one band per axis) ──
    const drawStdBand = (stats, color, label) => {
      if (!stats || stats.std <= 0) return;
      ctx.save();
      ctx.lineWidth = 1;
      ctx.font = '9px monospace';
      ctx.textAlign = 'right';
      ctx.setLineDash([4, 4]);
      for (const offset of [-stats.std, stats.std]) {
        const v = stats.mean + offset;
        if (v < yMin || v > yMax) continue;
        const y = yPixel(v);
        ctx.strokeStyle = color;
        ctx.beginPath();
        ctx.moveTo(margin.left, y);
        ctx.lineTo(margin.left + plotW, y);
        ctx.stroke();
      }
      ctx.setLineDash([]);
      const labelV = Math.min(Math.max(stats.mean + stats.std, yMin), yMax);
      ctx.fillStyle = color;
      ctx.fillText(`${label} ±${stats.std.toFixed(3)} °/s`,
                   margin.left + plotW - 4, yPixel(labelV) - 3);
      ctx.restore();
    };

    drawStdBand(computeStats(smoothAxis1), palette.axis1, 'σ1');
    drawStdBand(computeStats(smoothAxis2), palette.axis2, 'σ2');

    // ── Axis border ──
    ctx.strokeStyle = palette.border;
    ctx.lineWidth = 0.5;
    ctx.strokeRect(margin.left, margin.top, plotW, plotH);
  }

  /**
   * Format database object type name.
   * @param {string} type
   * @returns {string}
   */
  function formatTypeName(type) {
    if (!type) return '—';
    const map = {
      'STAR': 'Star',
      'GALAXY': 'Galaxy',
      'NEBULA': 'Nebula',
      'OPEN_CLUSTER': 'Open Cluster',
      'GLOBULAR_CLUSTER': 'Globular Cluster',
      'PLANETARY_NEBULA': 'Planetary Nebula',
      'ASTEROID': 'Asteroid',
      'COMET': 'Comet',
      'PLANET': 'Planet',
      'SATELLITE': 'Satellite',
      'OTHER': 'Other',
    };
    return map[type] || type;
  }

  /**
   * Fetch full database object details when tracking a DB object.
   * Caches by name to avoid repeated lookups.
   * @param {string} objectName
   */
  async function fetchDbObjectDetails(objectName) {
    if (!objectName || _dbObjectCache[objectName]) return;

    try {
      // Try to get by name via search
      const result = await Api.searchObjects({ name: objectName, limit: 1 });
      if (result && result.objects && result.objects.length > 0) {
        const obj = result.objects[0];
        _dbObjectCache[objectName] = {
          type: obj.object_type,
          vMag: obj.v_magnitude,
          catalogName: obj.catalog_name,
          catalogId: obj.catalog_id,
          constellation: obj.custom_fields?.constellation,
          spectralType: obj.spectral_type,
          distanceLy: obj.distance_ly,
        };
        // Re-render the tracking card with DB details
        updateTrackingCardWithDbInfo(objectName);
      } else {
        // Mark as not found in DB to avoid repeated lookups
        _dbObjectCache[objectName] = null;
      }
    } catch (e) {
      // Silently fail — DB may be unavailable
      _dbObjectCache[objectName] = null;
    }
  }

  /**
   * Update the tracking card to show cached DB object details.
   * @param {string} objectName
   */
  function updateTrackingCardWithDbInfo(objectName) {
    const trackEl = $('#tracking-content');
    if (!trackEl) return;

    const dbInfo = _dbObjectCache[objectName];
    if (!dbInfo) return;

    // Append DB details after existing content
    const dbSection = document.createElement('div');
    dbSection.id = 'tracking-db-info';
    dbSection.style.cssText = 'margin-top:8px; padding-top:8px; border-top:1px solid var(--border-color, #444);';

    let html = '<div style="font-size:0.85em; opacity:0.85; margin-bottom:4px;">Database Object</div>';
    if (dbInfo.type) {
      html += `<div class="stat-row"><span class="stat-label">Type</span><span class="stat-value">${formatTypeName(dbInfo.type)}</span></div>`;
    }
    if (dbInfo.catalogName && dbInfo.catalogId) {
      html += `<div class="stat-row"><span class="stat-label">Catalog</span><span class="stat-value">${dbInfo.catalogName} #${dbInfo.catalogId}</span></div>`;
    }
    if (dbInfo.vMag !== undefined && dbInfo.vMag !== null) {
      html += `<div class="stat-row"><span class="stat-label">V Magnitude</span><span class="stat-value">${formatNumber(dbInfo.vMag, 2)}</span></div>`;
    }
    if (dbInfo.constellation) {
      html += `<div class="stat-row"><span class="stat-label">Constellation</span><span class="stat-value">${dbInfo.constellation}</span></div>`;
    }
    if (dbInfo.spectralType) {
      html += `<div class="stat-row"><span class="stat-label">Spectral Type</span><span class="stat-value">${dbInfo.spectralType}</span></div>`;
    }
    if (dbInfo.distanceLy) {
      html += `<div class="stat-row"><span class="stat-label">Distance</span><span class="stat-value">${formatNumber(dbInfo.distanceLy, 1)} ly</span></div>`;
    }

    dbSection.innerHTML = html;
    trackEl.appendChild(dbSection);
  }

  /**
   * Remove the DB info section from the tracking card.
   */
  function removeDbInfoSection() {
    const existing = $('#tracking-db-info');
    if (existing) existing.remove();
  }

  /**
   * Render the state-transition diagnostics: the reason of the current state
   * (e.g. the error message that put the controller into ERROR) and the last
   * three errors.  All dynamic text is escaped — error messages are free-form
   * strings from the controller.
   *
   * @param {object} state - Formatted controller state from the API
   * @returns {string} HTML fragment
   */
  function renderStateDiagnostics(state) {
    const esc = (s) => {
      const text = String(s == null ? '' : s);
      if (typeof Utils !== 'undefined' && typeof Utils.escapeHtml === 'function') {
        return Utils.escapeHtml(text);
      }
      return text;
    };
    // Dynamic headings ("Recent Errors (3)") cannot be matched by the exact-text
    // i18n map in localizeStatusPanel(), so translate them directly.
    const tr8n = (key, fallback) => {
      if (typeof I18n !== 'undefined' && typeof I18n.t === 'function') {
        return I18n.t(key, fallback);
      }
      return fallback;
    };
    const fmtTime = (ts) => {
      if (!ts) return '';
      try {
        return (typeof Utils !== 'undefined' && Utils.formatTime)
          ? Utils.formatTime(ts)
          : new Date(ts).toLocaleTimeString();
      } catch (e) {
        return String(ts);
      }
    };
    const status = String(state.status || '').toUpperCase();
    const reason = String(state.state_reason || '').trim();
    const errors = Array.isArray(state.recent_errors)
      ? state.recent_errors.slice(-3)
      : [];
    const transitions = Array.isArray(state.recent_transitions)
      ? state.recent_transitions.slice(-3)
      : [];

    let html = '';
    if (reason) {
      html += `
        <div class="stat-row">
          <span class="stat-label">${esc(tr8n('status.lbl_state_reason', 'State Reason'))}</span>
          <span class="stat-value ${status === 'ERROR' ? 'danger' : ''}">${esc(reason)}</span>
        </div>`;
    }
    if (errors.length > 0) {
      html += `<div class="stat-section-label">${esc(tr8n('status.lbl_recent_errors', 'Recent Errors'))} (${errors.length})</div>`;
      errors.forEach((e) => {
        html += `
        <div class="stat-row">
          <span class="stat-label">${esc(fmtTime(e.timestamp))}</span>
          <span class="stat-value danger">${esc(e.message)}</span>
        </div>`;
      });
    } else if (status === 'ERROR') {
      html += `
        <div class="stat-row">
          <span class="stat-label">${esc(tr8n('status.lbl_recent_errors', 'Recent Errors'))}</span>
          <span class="stat-value muted">${esc(tr8n('status.lbl_none_recorded', 'none recorded'))}</span>
        </div>`;
    }
    if (transitions.length > 0) {
      html += `<div class="stat-section-label">${esc(tr8n('status.lbl_recent_state_changes', 'Recent State Changes'))} (${transitions.length})</div>`;
      transitions.forEach((tr) => {
        html += `
        <div class="stat-row">
          <span class="stat-label">${esc(fmtTime(tr.timestamp))}</span>
          <span class="stat-value">${esc(tr.from)} → ${esc(tr.to)}${tr.reason ? ' · ' + esc(tr.reason) : ''}</span>
        </div>`;
      });
    }
    return html;
  }

  // HA winding budget row (P1-8): how close the unwrapped HA axis is to its
  // cable-wrap stop.  Colour-coded: orange within 90°, red within 30°.
  function renderWindingRow(state) {
    const w = state && state.winding;
    if (!w) return '';
    const axis1 = Number(w.axis1);
    if (!Number.isFinite(axis1)) return '';
    const margin = Number(w.margin);
    const t = (key, fallback) =>
      (typeof I18n !== 'undefined' && typeof I18n.t === 'function') ? I18n.t(key, fallback) : fallback;
    const cls = Number.isFinite(margin) && margin <= 30 ? 'danger'
      : (Number.isFinite(margin) && margin <= 90 ? 'warning' : '');
    const marginTxt = Number.isFinite(margin)
      ? ` (${formatNumber(margin, 1)}° ${t('status.lbl_winding_margin', 'margin')})`
      : '';
    return `
        <div class="stat-row">
          <span class="stat-label">${t('status.lbl_winding', 'HA Winding')}</span>
          <span class="stat-value ${cls}">${formatNumber(axis1, 1)}°${marginTxt}</span>
        </div>`;
  }

  /**
   * Update the mount status card with new state data.
   * Called by the main app's polling loop.
   *
   * @param {object} state - Formatted controller state from the API
   */
  function render(state) {
    if (!state) {
      showPlaceholder('mount-status-content', 'Connecting to mount controller...');
      showPlaceholder('position-content', 'Waiting for data...');
      showPlaceholder('environment-content', 'Waiting for data...');
      showPlaceholder('location-content', 'Waiting for data...');
      showPlaceholder('tracking-content', 'Waiting for data...');
      showPlaceholder('state-history-content', 'Waiting for data...');
      return;
    }

    // Refresh the chart from the controller's status-derived velocity history.
    // If the history endpoint is not available, append live status readings
    // until it recovers so the chart is never left empty.
    _latestLiveRates = {
      axis1: state.actual_rate_axis1 ?? 0,
      axis2: state.actual_rate_axis2 ?? 0,
    };
    if (_velocityHistoryFallback) {
      appendLiveVelocitySample(_latestLiveRates.axis1, _latestLiveRates.axis2);
    }
    refreshVelocityHistory();

    // Update status badge
    const badge = $('#status-badge');
    if (badge) {
      const status = (state.status || 'UNKNOWN').toLowerCase();
      badge.className = `status-badge ${status}`;
      badge.textContent = state.status || 'UNKNOWN';
    }

    // Mount status card
    const statusEl = $('#mount-status-content');
    if (statusEl) {
      statusEl.innerHTML = `
        <div class="stat-row">
          <span class="stat-label">Status</span>
          <span class="stat-value ${getStatusClass(state.status)}">${state.status || 'UNKNOWN'}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Encoders</span>
          <span class="stat-value ${state.encoders_enabled ? 'success' : 'muted'}">
            ${state.encoders_enabled ? '<span class="status-icon success"></span> Enabled' : '<span class="status-icon danger"></span> Disabled'}
          </span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Guider</span>
          <span class="stat-value ${state.guider_active ? 'success' : ''}">
            ${state.guider_active ? '<span class="status-icon success"></span> Active' : '<span class="status-icon muted"></span> Inactive'}
          </span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Pier Side</span>
          <span class="stat-value">${state.pier_side === 1 ? 'East' : state.pier_side === -1 ? 'West' : '—'}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Meridian Flip</span>
          <span class="stat-value">${state.meridian_flipped ? '<span class="status-icon success"></span> Done' : '—'}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Time to Meridian</span>
          <span class="stat-value">${formatNumber(state.time_to_meridian, 2)} h</span>
        </div>${renderWindingRow(state)}
      `;
    }

    // State History card: why the current status was entered, the last 3
    // errors and the last 3 state transitions (separate panel in Status tab).
    const historyEl = $('#state-history-content');
    if (historyEl) {
      const diag = renderStateDiagnostics(state);
      historyEl.innerHTML = diag ||
        '<div class="status-placeholder">No state changes recorded yet</div>';
    }

    // Position card
    const posEl = $('#position-content');
    if (posEl) {
      posEl.innerHTML = `
        <div class="stat-section-label">Servo Position (motor shaft)</div>
        <div class="stat-row">
          <span class="stat-label">Axis 1</span>
          <span class="stat-value highlight">${formatAngleDeg(state.position?.axis1, true)}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Axis 2</span>
          <span class="stat-value highlight">${formatAngleDeg(state.position?.axis2, true)}</span>
        </div>
        <div class="stat-section-label">Motor Velocity (actual)</div>
        <div class="stat-row">
          <span class="stat-label">Axis 1</span>
          <span class="stat-value highlight">${formatNumber(state.actual_rate_axis1, 6)} °/s</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Axis 2</span>
          <span class="stat-value highlight">${formatNumber(state.actual_rate_axis2, 6)} °/s</span>
        </div>
        <div class="stat-section-label">Telescope (after gear ratio)</div>
        <div class="stat-row">
          <span class="stat-label">Axis 1</span>
          <span class="stat-value highlight">${formatAngleDeg(state.telescope?.axis1, true)}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Axis 2</span>
          <span class="stat-value highlight">${formatAngleDeg(state.telescope?.axis2, true)}</span>
        </div>
        <div class="stat-section-label">Tracking Rates</div>
        <div class="stat-row">
          <span class="stat-label">RA</span>
          <span class="stat-value">${formatNumber(state.tracking_rate_ra, 4)} "/s</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Dec</span>
          <span class="stat-value">${formatNumber(state.tracking_rate_dec, 4)} "/s</span>
        </div>
      `;
    }

    // Environment card
    const envEl = $('#environment-content');
    if (envEl) {
      envEl.innerHTML = `
        <div class="stat-row">
          <span class="stat-label">Temperature</span>
          <span class="stat-value">${formatNumber(state.temperature, 1)} °C</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Pressure</span>
          <span class="stat-value">${formatNumber(state.pressure, 1)} hPa</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Humidity</span>
          <span class="stat-value">${formatNumber((state.humidity || 0) * 100, 1)} %</span>
        </div>
      `;
    }

    // Location card
    const locEl = $('#location-content');
    if (locEl) {
      const loc = state.location;
      locEl.innerHTML = loc ? `
        <div class="stat-row">
          <span class="stat-label">Latitude</span>
          <span class="stat-value highlight">${formatNumber(loc.latitude, 4)} °</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Longitude</span>
          <span class="stat-value highlight">${formatNumber(loc.longitude, 4)} °</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Altitude</span>
          <span class="stat-value highlight">${formatNumber(loc.altitude, 0)} m</span>
        </div>
      ` : `
        <div class="status-placeholder">Location unavailable</div>
      `;
    }

    // Tracking card
    const trackEl = $('#tracking-content');
    if (trackEl) {
      const tracked = state.tracked_object;
      const objectName = tracked ? (tracked.name || '').trim() : '';

      // Track object name changes to manage DB info section
      if (_lastTrackedName !== objectName) {
        removeDbInfoSection();
        _lastTrackedName = objectName;
        // If tracking a new object, trigger async DB lookup
        if (objectName && !_dbObjectCache[objectName]) {
          fetchDbObjectDetails(objectName);
        }
      }

      trackEl.innerHTML = tracked ? `
        <div class="stat-row">
          <span class="stat-label">Target</span>
          <span class="stat-value">${tracked.name || 'Unknown'}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">RA</span>
          <span class="stat-value">${formatRA(tracked.ra)}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Dec</span>
          <span class="stat-value">${formatDec(tracked.dec)}</span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Tracking Error RA</span>
          <span class="stat-value ${getErrorClass(tracked.tracking_error_ra)}">
            ${formatNumber(tracked.tracking_error_ra, 2)}"
          </span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Tracking Error Dec</span>
          <span class="stat-value ${getErrorClass(tracked.tracking_error_dec)}">
            ${formatNumber(tracked.tracking_error_dec, 2)}"
          </span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Tracking Performance</span>
          <span class="stat-value ${getPerformanceClass(state.tracking_performance)}">
            ${formatNumber(state.tracking_performance, 1)}%
          </span>
        </div>
        <div class="stat-row">
          <span class="stat-label">Pointing Error</span>
          <span class="stat-value ${getErrorClass(state.pointing_error)}">
            ${formatNumber(state.pointing_error, 2)}"
          </span>
        </div>
      ` : `
        <div class="status-placeholder">Not tracking any object</div>
      `;

      // If DB info is already cached, append it immediately
      if (objectName && _dbObjectCache[objectName]) {
        updateTrackingCardWithDbInfo(objectName);
      }
    }

    // Translate the static English labels emitted by the templates above.
    localizeStatusPanel();
  }

  // Known English labels used inside the status templates. Mapping them to
  // i18n keys keeps the status cards localized without rewriting every
  // template string.
  const STATUS_LABEL_KEYS = {
    'Status': 'status.lbl_status',
    'Encoders': 'status.lbl_encoders',
    'Guider': 'status.lbl_guider',
    'Pier Side': 'status.lbl_pier_side',
    'Meridian Flip': 'status.lbl_meridian_flip',
    'Time to Meridian': 'status.lbl_time_to_meridian',
    'Servo Position (motor shaft)': 'status.lbl_servo_position',
    'Telescope (after gear ratio)': 'status.lbl_telescope_position',
    'Motor Velocity (actual)': 'status.lbl_motor_velocity',
    'Tracking Rates': 'status.lbl_tracking_rates',
    'Axis 1': 'status.lbl_axis1',
    'Axis 2': 'status.lbl_axis2',
    'RA': 'status.lbl_ra',
    'Dec': 'status.lbl_dec',
    'Altitude': 'status.lbl_altitude',
    'Latitude': 'status.lbl_latitude',
    'Longitude': 'status.lbl_longitude',
    'Temperature': 'status.lbl_temperature',
    'Pressure': 'status.lbl_pressure',
    'Humidity': 'status.lbl_humidity',
    'Target': 'status.lbl_target',
    'Type': 'status.lbl_type',
    'Catalog': 'status.lbl_catalog',
    'Constellation': 'status.lbl_constellation',
    'Spectral Type': 'status.lbl_spectral_type',
    'V Magnitude': 'status.lbl_v_magnitude',
    'Distance': 'status.lbl_distance',
    'Tracking Error RA': 'status.lbl_tracking_error_ra',
    'Tracking Error Dec': 'status.lbl_tracking_error_dec',
    'Tracking Performance': 'status.lbl_tracking_performance',
    'Pointing Error': 'status.lbl_pointing_error',
    'Enabled': 'status.lbl_enabled',
    'Disabled': 'status.lbl_disabled',
    'Active': 'status.lbl_active',
    'Inactive': 'status.lbl_inactive',
    'Done': 'status.lbl_done',
    'Not tracking any object': 'status.lbl_not_tracking',
    'State Reason': 'status.lbl_state_reason',
    'Recent Errors': 'status.lbl_recent_errors',
    'Recent State Changes': 'status.lbl_recent_state_changes',
  };

  function localizeStatusPanel() {
    if (typeof I18n === 'undefined' || typeof I18n.t !== 'function') return;
    const panel = document.getElementById('panel-status');
    if (!panel) return;
    const walker = document.createTreeWalker(panel, NodeFilter.SHOW_TEXT);
    let node;
    while ((node = walker.nextNode())) {
      const trimmed = node.nodeValue.trim();
      const key = STATUS_LABEL_KEYS[trimmed];
      if (key) {
        node.nodeValue = node.nodeValue.replace(trimmed, I18n.t(key, trimmed));
      }
    }
  }

  /**
   * Show a placeholder message in a card body.
   * @param {string} elementId
   * @param {string} message
   */
  function showPlaceholder(elementId, message) {
    const el = $(`#${elementId}`);
    if (el) {
      el.innerHTML = `<div class="status-placeholder">${message}</div>`;
    }
  }

  /**
   * Get CSS class based on mount status.
   * @param {string} status
   * @returns {string}
   */
  function getStatusClass(status) {
    switch ((status || '').toLowerCase()) {
      case 'tracking':  return 'success';
      case 'slewing':   return 'warning';
      case 'error':     return 'danger';
      case 'parked':    return 'highlight';
      default:          return '';
    }
  }

  /**
   * Get CSS class based on error magnitude.
   * @param {number} error - Error in arcseconds
   * @returns {string}
   */
  function getErrorClass(error) {
    if (error === null || error === undefined) return '';
    if (error > 2.0) return 'danger';
    if (error > 0.5) return 'warning';
    return 'success';
  }

  /**
   * Get CSS class based on performance percentage.
   * @param {number} perf
   * @returns {string}
   */
  function getPerformanceClass(perf) {
    if (perf === null || perf === undefined) return '';
    if (perf < 80) return 'danger';
    if (perf < 95) return 'warning';
    return 'success';
  }

  // Public API
  return { render, redrawVelocityChart };
})();
