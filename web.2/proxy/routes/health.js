/**
 * Health Routes — Database and system health checks
 */
'use strict';

const express = require('express');
const router = express.Router();
const { dbGrpcCall } = require('../grpc/client');
const { errorResponse } = require('../grpc/converters');

/**
 * GET /api/db/health
 * Check database service health.
 */
router.get('/health', async (req, res) => {
  try {
    // The ObjectDatabaseService proto does not expose a HealthCheck RPC;
    // GetDatabaseStats is the cheapest call that proves the service is alive.
    const result = await dbGrpcCall('GetDatabaseStats', {}, 5);
    res.json({ status: 'healthy', connected: true, ...result });
  } catch (err) {
    errorResponse(res, 503, 'Database health check failed', err.message);
  }
});

module.exports = router;
