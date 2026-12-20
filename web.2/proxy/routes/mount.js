/**
 * Mount Control Routes — Slew, Track, Park, Stop
 */
'use strict';

const express = require('express');
const router = express.Router();
const { grpcCall } = require('../grpc/client');
const { formatState, errorResponse } = require('../grpc/converters');

// Mount geographic location (latitude/longitude/altitude) rarely changes, so
// cache the value from GetConfiguration to avoid an extra gRPC call on every
// /api/status poll.
let locationCache = { value: null, expiresAt: 0 };
const LOCATION_CACHE_TTL_MS = 60000;

async function getMountLocation() {
  const now = Date.now();
  if (locationCache.value && now < locationCache.expiresAt) {
    return locationCache.value;
  }
  try {
    const cfg = await grpcCall('GetConfiguration', {});
    const location = {
      latitude: Number(cfg.latitude || 0),
      longitude: Number(cfg.longitude || 0),
      altitude: Number(cfg.altitude || 0),
    };
    locationCache = { value: location, expiresAt: now + LOCATION_CACHE_TTL_MS };
    return location;
  } catch (_) {
    return locationCache.value || null;
  }
}

/**
 * Convert a query-string timestamp (ISO-8601, epoch seconds or epoch ms)
 * to a protobuf Timestamp object. Returns null for empty/invalid input.
 */
function parseTimestampQuery(value) {
  if (value === undefined || value === null || value === '') return null;
  let ms;
  if (typeof value === 'object') {
    if (value.seconds !== undefined) {
      return {
        seconds: Math.floor(Number(value.seconds) || 0),
        nanos: Math.floor(Number(value.nanos) || 0),
      };
    }
    return null;
  }
  const numeric = Number(value);
  if (Number.isFinite(numeric)) {
    // Heuristic: values below 1e12 are epoch seconds, otherwise milliseconds.
    ms = numeric < 1e12 ? numeric * 1000 : numeric;
  } else {
    const parsed = Date.parse(String(value));
    if (Number.isNaN(parsed)) return null;
    ms = parsed;
  }
  return {
    seconds: Math.floor(ms / 1000),
    nanos: Math.floor((ms % 1000) * 1000000),
  };
}

/**
 * Convert a protobuf Timestamp (possibly with string seconds from protobufjs)
 * to epoch milliseconds.
 */
function timestampToMs(ts) {
  if (!ts) return null;
  if (typeof ts === 'number') {
    return ts < 1e12 ? ts * 1000 : ts;
  }
  const seconds = Number(ts.seconds || 0);
  const nanos = Number(ts.nanos || 0);
  if (seconds === 0 && nanos === 0) return null;
  return seconds * 1000 + nanos / 1e6;
}

/**
 * GET /api/status
 * Returns the current mount controller state.
 */
router.get('/status', async (req, res) => {
  try {
    const state = await grpcCall('GetState', {});
    const formatted = formatState(state);
    formatted.location = await getMountLocation();
    // DEBUG: log raw gRPC position data
    const cp = state.current_position;
    console.log('[DEBUG /api/status] current_position:', cp ? JSON.stringify(cp) : 'MISSING',
                '| telescope_axis1:', state.telescope_axis1,
                '| telescope_axis2:', state.telescope_axis2,
                '| actual_rate_axis1:', state.actual_rate_axis1,
                '| actual_rate_axis2:', state.actual_rate_axis2);
    res.json(formatted);
  } catch (err) {
    errorResponse(res, 503, 'Mount controller unreachable', err.message);
  }
});

/**
 * GET /api/mount/velocity-history
 * Returns controller-side status-derived velocity samples for a time range.
 * Query: start_time?, end_time? (ISO-8601, epoch seconds or epoch ms).
 * Omitted bounds default to the full in-memory retained window / now.
 */
router.get('/mount/velocity-history', async (req, res) => {
  try {
    const request = {};
    const start = parseTimestampQuery(req.query.start_time);
    const end = parseTimestampQuery(req.query.end_time);
    if (start) request.start_time = start;
    if (end) request.end_time = end;

    const history = await grpcCall('GetVelocityHistory', request, 5);
    const samples = (history.samples || []).map(sample => ({
      timestamp: timestampToMs(sample.timestamp),
      actual_rate_axis1: Number(sample.actual_rate_axis1) || 0,
      actual_rate_axis2: Number(sample.actual_rate_axis2) || 0,
    })).filter(sample => sample.timestamp !== null);

    res.json({
      samples,
      window_start: timestampToMs(history.window_start),
      window_end: timestampToMs(history.window_end),
      retention_minutes: Number(history.retention_minutes) || 10,
      sample_interval_ms: Number(history.sample_interval_ms) || 1000,
    });
  } catch (err) {
    errorResponse(res, 502, 'Failed to get velocity history', err.message);
  }
});

/**
 * POST /api/slew
 * Slew to equatorial coordinates.
 * Body: { ra: number, dec: number }
 */
router.post('/slew', async (req, res) => {
  try {
    const { ra, dec } = req.body;

    if (ra === undefined || dec === undefined) {
      return errorResponse(res, 400, 'Missing required fields: ra, dec');
    }
    if (typeof ra !== 'number' || ra < 0 || ra >= 24) {
      return errorResponse(res, 400, 'RA must be a number in range [0, 24)');
    }
    if (typeof dec !== 'number' || dec < -90 || dec > 90) {
      return errorResponse(res, 400, 'Dec must be a number in range [-90, 90]');
    }

    await grpcCall('SlewToCoordinates', { ra, dec });
    res.json({ success: true, message: `Slewing to RA=${ra}h, Dec=${dec}°` });
  } catch (err) {
    errorResponse(res, 502, 'Slew failed', err.message);
  }
});

/**
 * POST /api/track
 * Slew to equatorial coordinates and start tracking (sidereal).
 * Body: { ra: number, dec: number }
 */
router.post('/track', async (req, res) => {
  try {
    const { ra, dec } = req.body;

    if (ra === undefined || dec === undefined) {
      return errorResponse(res, 400, 'Missing required fields: ra, dec');
    }
    if (typeof ra !== 'number' || ra < 0 || ra >= 24) {
      return errorResponse(res, 400, 'RA must be a number in range [0, 24)');
    }
    if (typeof dec !== 'number' || dec < -90 || dec > 90) {
      return errorResponse(res, 400, 'Dec must be a number in range [-90, 90]');
    }

    await grpcCall('TrackObject', { ra, dec });
    res.json({ success: true, message: `Tracking RA=${ra}h, Dec=${dec}°` });
  } catch (err) {
    errorResponse(res, 502, 'Track failed', err.message);
  }
});

/**
 * POST /api/stop
 * Stop all motion.
 */
router.post('/stop', async (req, res) => {
  try {
    await grpcCall('Stop', {});
    res.json({ success: true, message: 'Mount stopped' });
  } catch (err) {
    errorResponse(res, 502, 'Stop failed', err.message);
  }
});

/**
 * POST /api/park
 * Park the mount.
 */
router.post('/park', async (req, res) => {
  try {
    await grpcCall('Park', {});
    res.json({ success: true, message: 'Park initiated' });
  } catch (err) {
    errorResponse(res, 502, 'Park failed', err.message);
  }
});

/**
 * POST /api/unpark
 * Unpark the mount.
 */
router.post('/unpark', async (req, res) => {
  try {
    await grpcCall('Unpark', {});
    res.json({ success: true, message: 'Unparked' });
  } catch (err) {
    errorResponse(res, 502, 'Unpark failed', err.message);
  }
});

/**
 * POST /api/unwind-ha
 * Rotate the HA axis one full turn toward zero winding (P2-10).
 */
router.post('/unwind-ha', async (req, res) => {
  try {
    await grpcCall('UnwindHa', {});
    res.json({ success: true, message: 'Unwind HA initiated' });
  } catch (err) {
    errorResponse(res, 502, 'Unwind HA failed', err.message);
  }
});

/**
 * GET /api/mount/orientation
 * Get current mount orientation quaternion (for CASUAL mount type).
 */
router.get('/mount/orientation', async (req, res) => {
  try {
    const orientation = await grpcCall('GetMountOrientation', {});
    res.json({
      qx: Number(orientation.qx || 0),
      qy: Number(orientation.qy || 0),
      qz: Number(orientation.qz || 0),
      qw: Number(orientation.qw || 1),
    });
  } catch (err) {
    errorResponse(res, 502, 'Get mount orientation failed', err.message);
  }
});

/**
 * POST /api/mount/orientation
 * Set mount orientation quaternion (for CASUAL mount type).
 * Body: { qx, qy, qz, qw }
 */
router.post('/mount/orientation', async (req, res) => {
  try {
    const { qx, qy, qz, qw } = req.body || {};

    if (qx === undefined || qy === undefined || qz === undefined || qw === undefined) {
      return errorResponse(res, 400, 'Missing required fields: qx, qy, qz, qw');
    }
    const components = [qx, qy, qz, qw];
    if (!components.every((c) => typeof c === 'number' && Number.isFinite(c))) {
      return errorResponse(res, 400, 'Quaternion components must be finite numbers');
    }

    await grpcCall('SetMountOrientation', { qx, qy, qz, qw });
    res.json({ success: true, message: 'Mount orientation updated', qx, qy, qz, qw });
  } catch (err) {
    errorResponse(res, 502, 'Set mount orientation failed', err.message);
  }
});

module.exports = router;
