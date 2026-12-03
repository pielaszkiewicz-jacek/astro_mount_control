/**
 * Astro Mount Control — HTTP/JSON API client (web.2 / TailAdmin UI).
 * Bridges the SPA to the existing Express/gRPC proxy (served from web.2/proxy).
 */
const Api = (() => {
  'use strict';

  const BASE_URL = '/api';

  function stripApiPrefix(path) {
    if (typeof path === 'string' && path.startsWith('/api')) return path.slice(4);
    return path;
  }

  async function request(path, options = {}) {
    const url = `${BASE_URL}${stripApiPrefix(path)}`;
    const timeout = options.timeout || 30000;
    const fetchOpts = { ...options };
    delete fetchOpts.timeout;

    const headers = {
      Accept: 'application/json',
      ...(options.body && !(options.body instanceof FormData) ? { 'Content-Type': 'application/json' } : {}),
      ...(options.headers || {}),
    };

    try {
      const response = await fetch(url, {
        ...fetchOpts,
        headers,
        signal: AbortSignal.timeout(timeout),
        body: options.body
          ? (typeof options.body === 'string' || options.body instanceof FormData
            ? options.body
            : JSON.stringify(options.body))
          : undefined,
      });

      const text = await response.text();
      let data = null;
      if (text) {
        try { data = JSON.parse(text); } catch (_) { data = { raw: text }; }
      }

      if (!response.ok) {
        const base = (data && (data.error || data.message)) || `HTTP ${response.status}`;
        const details = data && data.details ? `: ${data.details}` : '';
        throw new Error(base + details);
      }
      return data;
    } catch (err) {
      if (err.name === 'TimeoutError') throw new Error('Request timed out');
      if (err.name === 'AbortError') throw new Error('Request aborted');
      if (err.message === 'Failed to fetch') throw new Error('Cannot connect to proxy server — is it running?');
      throw err;
    }
  }

  const get = (path, options = {}) => request(path, { method: 'GET', ...options });
  const post = (path, body = {}, options = {}) => request(path, { method: 'POST', body, ...options });
  const put = (path, body = {}, options = {}) => request(path, { method: 'PUT', body, ...options });
  const del = (path, body = {}, options = {}) => request(path, { method: 'DELETE', body, ...options });

  // ── Mount ────────────────────────────────────────────────────────────
  const getStatus = () => get('/status');
  const slewToCoordinates = (ra, dec) => post('/slew', { ra, dec });
  const trackObject = (ra, dec) => post('/track', { ra, dec });
  const stopMount = () => post('/stop', {});
  const parkMount = () => post('/park', {});
  const unparkMount = () => post('/unpark', {});
  const homeMount = (axis1, axis2) => post('/home', { axis1, axis2 });
  const clearErrors = () => post('/clear-errors', {});

  // ── Axis ─────────────────────────────────────────────────────────────
  const axisMove = (axis, velocity, acceleration) => post('/axis/move', { axis, velocity, acceleration });
  const axisStop = (axis, deceleration) => post('/axis/stop', { axis, deceleration });
  const axisEmergencyStop = () => post('/axis/emergency-stop', {});
  const axisMoveRelative = (axis, offsetDeg, velocity, acceleration, deceleration) =>
    post('/axis/move-relative', { axis, offset_deg: offsetDeg, velocity, acceleration, deceleration });
  const axisMoveAbsolute = (axis, targetDeg, velocity, acceleration, deceleration) =>
    post('/axis/move-absolute', { axis, target_deg: targetDeg, velocity, acceleration, deceleration });
  const slewHorizontal = (altitude, azimuth) => post('/axis/slew-horizontal', { altitude, azimuth });

  // ── Mount orientation (CASUAL mounts) ────────────────────────────────
  const getMountOrientation = () => get('/mount/orientation');
  const setMountOrientation = (orient) => post('/mount/orientation', orient);

  // ── State ────────────────────────────────────────────────────────────
  const saveState = (filename) => post('/state/save', { filename });
  const loadState = (filename) => post('/state/load', { filename });

  // ── Configuration ────────────────────────────────────────────────────
  const getConfig = () => get('/config');
  const updateConfig = (config) => post('/config', config, { timeout: 60000 });
  const resetConfig = () => post('/config/reset', {});
  const resetConfigGroup = (group) => post('/config/reset-group', { group });
  const getAddresses = () => get('/config/addresses');
  const setAddresses = (payload) => post('/config/addresses', payload, { timeout: 60000 });
  const getExternalServices = () => get('/config/external-services');

  // ── Calibration ──────────────────────────────────────────────────────
  const getBootstrapStatus = () => get('/calibration/bootstrap/status');
  const addBootstrapMeasurement = (payload) => post('/calibration/bootstrap/measurements', payload);
  const clearBootstrapMeasurements = () => del('/calibration/bootstrap/measurements');
  const runBootstrap = () => post('/calibration/bootstrap/run', {}, { timeout: 120000 });
  const getTPointParameters = () => get('/calibration/tpoint/parameters');
  const addTPointMeasurement = (payload) => post('/calibration/tpoint/measurements', payload);
  const clearTPointMeasurements = () => del('/calibration/tpoint/measurements');
  const runTPoint = () => post('/calibration/tpoint/run', {}, { timeout: 120000 });

  // ── Object database ──────────────────────────────────────────────────
  const listObjects = (params = {}) => {
    const qs = new URLSearchParams();
    Object.entries(params).forEach(([k, v]) => {
      if (v !== undefined && v !== null && v !== '') qs.set(k, v);
    });
    return get(`/db/objects?${qs.toString()}`, { timeout: 60000 });
  };
  const searchObjects = (params = {}) => {
    const qs = new URLSearchParams();
    Object.entries(params).forEach(([k, v]) => {
      if (v !== undefined && v !== null && v !== '') qs.set(k, v);
    });
    return get(`/db/objects/search?${qs.toString()}`, { timeout: 60000 });
  };
  const getObject = (id) => get(`/db/objects/${encodeURIComponent(id)}`);
  const createObject = (data) => post('/db/objects', data, { timeout: 30000 });
  const updateObject = (id, data) => put(`/db/objects/${encodeURIComponent(id)}`, data, { timeout: 30000 });
  const deleteObject = (id) => del(`/db/objects/${encodeURIComponent(id)}`);
  const addFavorite = (objectId) => post('/db/favorites', { object_id: objectId });
  const removeFavorite = (objectId) => del(`/db/favorites/${encodeURIComponent(objectId)}`);
  const getFavorites = () => get('/db/favorites');
  const getDbStats = () => get('/db/stats');
  const getDbHealth = () => get('/db/health', { timeout: 8000 });
  const getTonightBest = (params = {}) => {
    const qs = new URLSearchParams();
    Object.entries(params).forEach(([k, v]) => { if (v !== undefined) qs.set(k, v); });
    return get(`/db/tonight?${qs.toString()}`, { timeout: 60000 });
  };
  const importCatalog = (payload) => post('/db/import', payload, { timeout: 300000 });
  const importUrl = (payload) => post('/db/import/url', payload, { timeout: 300000 });
  const getImportPresets = () => get('/db/import/presets');
  const importPreset = (name, overwrite) => post(`/db/import/preset/${encodeURIComponent(name)}`, { overwrite: !!overwrite }, { timeout: 300000 });

  // ── Tracking ─────────────────────────────────────────────────────────
  const getTrackingStatus = () => get('/tracking/status');
  const getTrackingMetrics = () => get('/tracking/metrics');
  const startTracking = (objectId, options = {}) => post('/tracking/start', { object_id: objectId, ...options }, { timeout: 120000 });
  const startTrackingWithData = (data) => post('/tracking/start-with-data', data, { timeout: 120000 });
  const uploadEphemeris = (data) => post('/tracking/upload', data, { timeout: 120000 });
  const stopTracking = () => post('/tracking/stop', {});
  const clearTrackingCache = () => post('/tracking/clear-cache', {});

  // ── Logs ─────────────────────────────────────────────────────────────
  const getLogs = (lines = 500, level) => {
    const qs = new URLSearchParams({ lines: String(lines) });
    if (level && level !== 'ALL') qs.set('level', level);
    return get(`/logs?${qs.toString()}`);
  };
  const streamLogs = () => new EventSource(`${BASE_URL}/logs/stream`);

  // ── Generic helpers for extended services ────────────────────────────
  const serviceGet = (path) => get(stripApiPrefix(path));
  const servicePost = (path, body = {}) => post(stripApiPrefix(path), body);

  return {
    request, get, post, put, del,
    getStatus, slewToCoordinates, trackObject, stopMount, parkMount, unparkMount, homeMount, clearErrors,
    axisMove, axisStop, axisEmergencyStop, axisMoveRelative, axisMoveAbsolute, slewHorizontal,
    getMountOrientation, setMountOrientation,
    saveState, loadState,
    getConfig, updateConfig, resetConfig, resetConfigGroup, getAddresses, setAddresses, getExternalServices,
    getBootstrapStatus, addBootstrapMeasurement, clearBootstrapMeasurements, runBootstrap,
    getTPointParameters, addTPointMeasurement, clearTPointMeasurements, runTPoint,
    listObjects, searchObjects, getObject, createObject, updateObject, deleteObject,
    addFavorite, removeFavorite, getFavorites, getDbStats, getDbHealth, getTonightBest,
    importCatalog, importUrl, getImportPresets, importPreset,
    getTrackingStatus, getTrackingMetrics, startTracking, startTrackingWithData,
    uploadEphemeris, stopTracking, clearTrackingCache,
    getLogs, streamLogs, serviceGet, servicePost,
  };
})();
