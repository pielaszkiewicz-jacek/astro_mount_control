/**
 * GPS Receiver Routes
 *
 * Proxies GPS operations to the standalone GpsService gRPC service
 * (astro_gps_server, default port 50059), independent of the weather service.
 */
'use strict';

const express = require('express');
const router = express.Router();
const { gpsGrpcCall } = require('../grpc/client');
const { errorResponse } = require('../grpc/converters');

function positionResponse(gps) {
  return {
    latitude: gps.latitude || 0,
    longitude: gps.longitude || 0,
    altitude_m: gps.altitude_m || 0,
    timestamp: gps.timestamp ? (Number(gps.timestamp.seconds) || 0) : 0,
    satellites_visible: gps.satellites_visible || 0,
    satellites_in_view: gps.satellites_in_view || 0,
    fix_quality: gps.fix_quality || 0,
    hdop: gps.hdop || 0,
    fix_valid: !!gps.fix_valid,
  };
}

/**
 * GET /api/gps
 * Returns the latest GPS fix from the GPS service.
 * `fix_valid=false` means no receiver is attached or the receiver has no fix
 * (coordinates/altitude are then zero and must not be applied to the mount).
 */
router.get('/', async (req, res) => {
  try {
    const gps = await gpsGrpcCall('GetGpsPosition', {});
    res.json(positionResponse(gps));
  } catch (err) {
    errorResponse(res, 503, 'GPS service unavailable', err.message);
  }
});

/**
 * GET /api/gps/position
 * Alias of GET /api/gps.
 */
router.get('/position', async (req, res) => {
  try {
    const gps = await gpsGrpcCall('GetGpsPosition', {});
    res.json(positionResponse(gps));
  } catch (err) {
    errorResponse(res, 503, 'GPS service unavailable', err.message);
  }
});

module.exports = router;
