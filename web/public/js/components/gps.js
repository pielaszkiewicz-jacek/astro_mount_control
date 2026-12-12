/**
 * GPS Receiver Panel Component
 *
 * Dedicated card for the weather service's GPS receiver. Polls
 * /api/weather/gps while the Weather tab is visible and shows the live fix.
 * When the fix is valid the mount controller automatically applies the
 * receiver's latitude/longitude/altitude as the observing-site location.
 *
 * The receiver also reports useful telemetry before it acquires a fix
 * (satellites used / in view, HDOP, fix quality and the last-sentence time),
 * so those are displayed even while `fix_valid` is false.
 */
const GPSComponent = (() => {
  'use strict';

  const POLL_INTERVAL_MS = 5000;
  let pollTimer = null;

  // NMEA GGA fix quality indicator → human-readable label.
  const FIX_QUALITY_LABELS = {
    0: 'No fix',
    1: 'GPS',
    2: 'DGPS',
    3: 'PPS',
    4: 'RTK fixed',
    5: 'RTK float',
    6: 'Estimated',
    7: 'Manual',
    8: 'Simulated',
  };

  function render() {
    return `
      <div class="gps-dashboard">
        <div class="sensor-grid">
          <div class="sensor-card">
            <span class="sensor-label">Latitude</span>
            <span class="sensor-value" id="gps-lat">--°</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Longitude</span>
            <span class="sensor-value" id="gps-lon">--°</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Altitude</span>
            <span class="sensor-value" id="gps-alt">-- m</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Satellites (used)</span>
            <span class="sensor-value" id="gps-sats">--</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Satellites in view</span>
            <span class="sensor-value" id="gps-sats-view">--</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">HDOP</span>
            <span class="sensor-value" id="gps-hdop">--</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Fix Quality</span>
            <span class="sensor-value" id="gps-quality">--</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Fix</span>
            <span class="sensor-value" id="gps-fix">--</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">Last Update</span>
            <span class="sensor-value" id="gps-time">--</span>
          </div>
        </div>

        <div id="gps-status" class="weather-safety" style="margin-top:12px; padding:10px 16px; border-radius:8px; font-weight:600; text-align:center; background:var(--color-text-secondary, rgba(128,128,128,0.12)); color:var(--color-text-secondary);">
          🛰 Waiting for GPS data…
        </div>

        <p style="margin-top:10px; font-size:0.8rem; color:var(--color-text-secondary);">
          When the receiver reports a valid fix, the mount site coordinates and
          altitude are updated automatically from GPS. Satellite counts, HDOP
          and fix quality are shown even before the first fix.
        </p>

        <div class="control-form" style="margin-top:8px;">
          <button class="btn btn-secondary" onclick="GPSComponent.refresh()">⟳ Refresh</button>
        </div>
      </div>`;
  }

  function refresh() {
    return Api.get('/api/weather/gps').then(data => {
      const hasFix = !!data.fix_valid;
      // Any NMEA sentence (GGA/RMC/GSV) updates the timestamp, so a non-zero
      // timestamp means the receiver is alive even without a fix.
      const ts = Number(data.timestamp) || 0;
      const hasData = ts > 0;

      const hasNum = v => v !== undefined && v !== null && v !== ''
        && !Number.isNaN(Number(v));
      const num = (v, digits) => hasNum(v) ? Number(v).toFixed(digits) : '--';

      const set = (id, text) => {
        const el = document.getElementById(id);
        if (el) el.textContent = text;
      };

      const satsUsed = hasNum(data.satellites_visible) ? Number(data.satellites_visible) : 0;
      const satsView = hasNum(data.satellites_in_view) ? Number(data.satellites_in_view) : 0;
      const hdop = Number(data.hdop);
      const hdopValid = hasData && Number.isFinite(hdop) && hdop > 0 && hdop < 90;
      const quality = hasData ? (Number(data.fix_quality) || 0) : null;

      // Coordinates/altitude are only meaningful with a valid fix.
      set('gps-lat', hasFix ? num(data.latitude, 6) + '°' : '--°');
      set('gps-lon', hasFix ? num(data.longitude, 6) + '°' : '--°');
      set('gps-alt', hasFix ? num(data.altitude_m, 1) + ' m' : '-- m');
      // Satellite/HDOP telemetry is reported by the receiver even without a fix.
      set('gps-sats', hasData ? String(satsUsed) : '--');
      set('gps-sats-view', hasData && satsView > 0 ? String(satsView) : '--');
      set('gps-hdop', hdopValid ? hdop.toFixed(2) : '--');
      set('gps-quality', quality === null
        ? '--'
        : (FIX_QUALITY_LABELS[quality] || `Q${quality}`));
      set('gps-fix', hasFix ? '✅ Valid' : (hasData ? '❌ No fix' : '--'));
      set('gps-time', ts ? new Date(ts * 1000).toLocaleTimeString() : '--');

      const status = document.getElementById('gps-status');
      if (status) {
        if (hasFix) {
          status.textContent = '✅ GPS fix acquired — mount site updated from receiver';
          status.style.background = 'var(--color-success-bg)';
          status.style.color = 'var(--color-success)';
        } else if (!hasData) {
          status.textContent = '🛰 Waiting for GPS data — no sentences received yet';
          status.style.background = 'var(--color-text-secondary, rgba(128,128,128,0.12))';
          status.style.color = 'var(--color-text-secondary)';
        } else if (satsView > 0 || satsUsed > 0) {
          const shown = satsView > 0 ? satsView : satsUsed;
          status.textContent = `⚠️ No GPS fix — ${shown} satellite${shown === 1 ? '' : 's'} in view, waiting for lock`;
          status.style.background = 'var(--color-warning-bg, rgba(255,152,0,0.12))';
          status.style.color = 'var(--color-warning, #ff9800)';
        } else {
          status.textContent = '⚠️ No GPS fix — receiver connected, no satellites in view yet';
          status.style.background = 'var(--color-danger-bg, rgba(244,67,54,0.1))';
          status.style.color = 'var(--color-danger)';
        }
      }
    }).catch(() => {
      App.showServiceUnavailable('panel-weather', 'Weather service (GPS)');
      const status = document.getElementById('gps-status');
      if (status) {
        status.textContent = '⚠️ GPS data unavailable — weather service unreachable';
        status.style.background = 'var(--color-danger-bg, rgba(244,67,54,0.1))';
        status.style.color = 'var(--color-danger)';
      }
    });
  }

  /** Start live polling (called when the Weather tab becomes visible). */
  function start() {
    stop();
    refresh();
    pollTimer = setInterval(refresh, POLL_INTERVAL_MS);
  }

  /** Stop live polling (called when another tab is selected). */
  function stop() {
    if (pollTimer !== null) {
      clearInterval(pollTimer);
      pollTimer = null;
    }
  }

  return { render, refresh, start, stop };
})();
