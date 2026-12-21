/**
 * Astronomical Mount Controller - Web Proxy Server
 *
 * HTTP/JSON proxy that bridges web applications to the gRPC backend.
 * Exposes RESTful endpoints consumed by the SPA frontend.
 *
 * Architecture:
 *   Browser (SPA) → HTTP/JSON → Proxy Server → gRPC → Mount Controller
 *
 * This file is the slim bootstrap (~200 lines). All route logic,
 * gRPC client management, and converters are in separate modules.
 */

'use strict';

const express = require('express');
const cors = require('cors');
const morgan = require('morgan');
const path = require('path');
const config = require('./config');
const {
  createGrpcClient,
  createDbGrpcClient,
  createDomeGrpcClient,
  createDerotatorGrpcClient,
  createWeatherGrpcClient,
  createGpsGrpcClient,
  createPowerGrpcClient,
  createSequencerGrpcClient,
  createFocuserGrpcClient,
  createGuiderGrpcClient,
  createPecGrpcClient,
  createCameraGrpcClient,
  createPulleyGrpcClient,
  createPidCalibrationGrpcClient,
  createNotificationsGrpcClient,
  createServiceConfigGrpcClient,
  createWeatherConfigGrpcClient,
  createGpsConfigGrpcClient,
  createPowerConfigGrpcClient,
  createSequencerConfigGrpcClient,
} = require('./grpc/client');
const errorHandler = require('./middleware/errorHandler');

// ─── Express App Setup ───────────────────────────────────────────────────────

const app = express();

// Middleware
app.use(cors({
  origin: config.cors.origins,
  methods: ['GET', 'POST', 'PUT', 'DELETE', 'OPTIONS'],
  allowedHeaders: ['Content-Type', 'Authorization'],
}));

app.use(express.json());
// Keep the request log out of the integration-test output.
if (process.env.NODE_ENV !== 'test') {
  app.use(morgan(config.proxy.host === '0.0.0.0' ? 'dev' : 'combined'));
}

// Serve static frontend files with no-cache headers for development
app.use(express.static(path.join(__dirname, '../public'), {
  maxAge: 0,
  etag: false,
  lastModified: false,
  setHeaders: (res) => {
    res.setHeader('Cache-Control', 'no-store, no-cache, must-revalidate, proxy-revalidate');
    res.setHeader('Pragma', 'no-cache');
    res.setHeader('Expires', '0');
  },
}));

// ─── Route Registration ──────────────────────────────────────────────────────

// Standalone routes (mounted at /api directly, not under a sub-path)
const { grpcCall } = require('./grpc/client');
const { errorResponse } = require('./grpc/converters');

app.post('/api/clear-errors', async (req, res) => {
  try {
    await grpcCall('ClearErrors', {});
    res.json({ success: true, message: 'Errors cleared' });
  } catch (err) {
    errorResponse(res, 502, 'Clear errors failed', err.message);
  }
});

app.post('/api/home', async (req, res) => {
  try {
    const {
      axis1, axis2, ra_hours, dec_degrees, object_query, object_name, reference,
    } = req.body || {};
    const request = {};
    if (axis1 !== undefined || axis2 !== undefined) {
      request.axis1 = Number(axis1 ?? 0);
      request.axis2 = Number(axis2 ?? 0);
    }
    if (ra_hours !== undefined) request.ra_hours = Number(ra_hours);
    if (dec_degrees !== undefined) request.dec_degrees = Number(dec_degrees);
    if (object_query !== undefined && object_query !== '') request.object_query = String(object_query);
    if (object_name !== undefined && object_name !== '') request.object_name = String(object_name);
    if (reference !== undefined && reference !== null && reference !== '') request.reference = reference;
    if (Object.keys(request).length === 0) {
      return errorResponse(res, 400,
        'Missing fields: provide axis1/axis2, ra_hours+dec_degrees, object_query, or reference');
    }
    await grpcCall('Home', request);
    res.json({ success: true, message: 'Mount reference set' });
  } catch (err) {
    errorResponse(res, 502, 'Home failed', err.message);
  }
});

app.use('/api', require('./routes/mount'));
app.use('/api/axis', require('./routes/axis'));
app.use('/api/calibration', require('./routes/calibration'));
app.use('/api/tracking', require('./routes/tracking'));
app.use('/api/config', require('./routes/config'));
app.use('/api/hal', require('./routes/hal'));
app.use('/api/services', require('./routes/services'));
app.use('/api/state', require('./routes/state'));
app.use('/api/db', require('./routes/database'));
app.use('/api/db', require('./routes/health'));
app.use('/api/logs', require('./routes/logs'));

// ─── Extended Services ───────────────────────────────────────────────────────

app.use('/api/pec', require('./routes/pec'));
app.use('/api/power', require('./routes/power'));
app.use('/api/guider', require('./routes/guider'));
app.use('/api/derotator', require('./routes/derotator'));
app.use('/api/sequencer', require('./routes/sequencer'));
app.use('/api/camera', require('./routes/camera'));
app.use('/api/focuser', require('./routes/focuser'));
app.use('/api/dome', require('./routes/dome'));
app.use('/api/weather', require('./routes/weather'));
app.use('/api/gps', require('./routes/gps'));
app.use('/api/pulley', require('./routes/pulley'));
app.use('/api/pidcal', require('./routes/pidCalibration'));
app.use('/api/lx200', require('./routes/lx200'));
app.use('/api/notifications', require('./routes/notifications'));
app.use('/api/version', require('./routes/version'));

// ─── Error Handling ──────────────────────────────────────────────────────────

app.use(errorHandler);

// ─── Startup ─────────────────────────────────────────────────────────────────
// Only bind the HTTP listener (and create the gRPC clients) when this module
// is executed directly (`node server.js`). When imported by an integration
// test the Express `app` is exported without opening a port, so supertest can
// drive it in-process.
if (require.main === module) {
  createGrpcClient();
  createDbGrpcClient();
  createDomeGrpcClient();
  createDerotatorGrpcClient();
  createWeatherGrpcClient();
  createGpsGrpcClient();
  createPowerGrpcClient();
  createSequencerGrpcClient();
  createFocuserGrpcClient();
  createGuiderGrpcClient();
  createPecGrpcClient();
  createCameraGrpcClient();
  createPulleyGrpcClient();
  createPidCalibrationGrpcClient();
  createNotificationsGrpcClient();
  createServiceConfigGrpcClient();
  createWeatherConfigGrpcClient();
  createGpsConfigGrpcClient();
  createPowerConfigGrpcClient();
  createSequencerConfigGrpcClient();

  app.listen(config.proxy.port, config.proxy.host, () => {
    console.log(`
╔══════════════════════════════════════════════════════════╗
║   Astro Mount Controller - Web Proxy Server            ║
║   Listening on http://${config.proxy.host}:${config.proxy.port}             ║
║   Mount gRPC:      ${config.grpc.host}:${config.grpc.port}                  ║
║   Database gRPC:   ${config.db.host}:${config.db.port}                      ║
║   Dome gRPC:       ${config.dome.host}:${config.dome.port}                  ║
║   Derotator gRPC:  ${config.derotator.host}:${config.derotator.port}        ║
║   Weather gRPC:    ${config.weather.host}:${config.weather.port}            ║
║   GPS gRPC:        ${config.gps.host}:${config.gps.port}                    ║
║   Power gRPC:      ${config.power.host}:${config.power.port}                ║
║   Sequencer gRPC:  ${config.sequencer.host}:${config.sequencer.port}        ║
║   Focuser gRPC:    ${config.focuser.host}:${config.focuser.port}            ║
║   Guider gRPC:     ${config.guider.host}:${config.guider.port}              ║
║   PEC gRPC:        ${config.pec.host}:${config.pec.port}                    ║
║   Camera gRPC:     ${config.camera.host}:${config.camera.port}              ║
║   Pulley gRPC:     ${config.pulley.host}:${config.pulley.port}              ║
║   Notifications:   ${config.notifications.host}:${config.notifications.port}║
╚══════════════════════════════════════════════════════════╝
  `);
  });
}

module.exports = app;

// Graceful shutdown
process.on('SIGINT', () => {
  console.log('\n[Shutdown] Received SIGINT, closing gRPC clients...');
  try {
    const gClient = require('./grpc/client');
    try { gClient.getGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getDbGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getDomeGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getDerotatorGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getWeatherGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getGpsGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getGpsConfigGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPowerGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getSequencerGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getFocuserGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getGuiderGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPecGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getCameraGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPulleyGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPidCalibrationGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getNotificationsGrpcClient().close(); } catch (e) { /* not initialized */ }
  } catch (e) {
    // Ignore module loading errors during shutdown
  }
  process.exit(0);
});

process.on('SIGTERM', () => {
  console.log('\n[Shutdown] Received SIGTERM, closing gRPC clients...');
  try {
    const gClient = require('./grpc/client');
    try { gClient.getGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getDbGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getDomeGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getDerotatorGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getWeatherGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getGpsGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getGpsConfigGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPowerGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getSequencerGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getFocuserGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getGuiderGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPecGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getCameraGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPulleyGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getPidCalibrationGrpcClient().close(); } catch (e) { /* not initialized */ }
    try { gClient.getNotificationsGrpcClient().close(); } catch (e) { /* not initialized */ }
  } catch (e) {
    // Ignore module loading errors during shutdown
  }
  process.exit(0);
});
