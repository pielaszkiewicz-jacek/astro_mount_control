/**
 * GPS Receiver Panel Component
 *
 * Dedicated card for the weather service's GPS receiver. Polls
 * /api/weather/gps while the Weather tab is visible and shows the live fix.
 * When the fix is valid the mount controller automatically applies the
 * receiver's latitude/longitude/altitude as the observing-site location.
 */
const GPSComponent = (() => {
  'use strict';

  const POLL_INTERVAL_MS = 5000;
  let pollTimer = null;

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
            <span class="sensor-label">Satellites</span>
            <span class="sensor-value" id="gps-sats">--</span>
          </div>
          <div class="sensor-card">
            <span class="sensor-label">HDOP</span>
            <span class="sensor-value" id="gps-hdop">--</span>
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
          altitude are updated automatically from GPS.
        </p>

        <div class="control-form" style="margin-top:8px;">
          <button class="btn btn-secondary" onclick="GPSComponent.refresh()">⟳ Refresh</button>
        </div>
      </div>`;
  }

  function refresh() {
    return Api.get('/api/weather/gps').then(data => {
      const hasFix = !!data.fix_valid;
      const num = (v, digits) => (v === undefined || v === null || Number.isNaN(Number(v)))
        ? '--'
        : Number(v).toFixed(digits);

      const set = (id, text) => {
        const el = document.getElementById(id);
        if (el) el.textContent = text;
      };

      set('gps-lat', hasFix ? num(data.latitude, 6) + '°' : '--°');
      set('gps-lon', hasFix ? num(data.longitude, 6) + '°' : '--°');
      set('gps-alt', hasFix ? num(data.altitude_m, 1) + ' m' : '-- m');
      set('gps-sats', hasFix ? String(Number(data.satellites_visible) || 0) : '--');
      set('gps-hdop', hasFix ? num(data.hdop, 2) : '--');
      set('gps-fix', hasFix ? '✅ Valid' : '❌ No fix');

      const ts = Number(data.timestamp) || 0;
      set('gps-time', ts ? new Date(ts * 1000).toLocaleTimeString() : '--');

      const status = document.getElementById('gps-status');
      if (status) {
        if (hasFix) {
          status.textContent = '✅ GPS fix acquired — mount site updated from receiver';
          status.style.background = 'var(--color-success-bg)';
          status.style.color = 'var(--color-success)';
        } else {
          status.textContent = '⚠️ No GPS fix — mount keeps its configured site coordinates';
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
