/**
 * PEC (Periodic Error Correction) Routes
 *
 * Proxies PEC operations to the PECService gRPC service, which is hosted
 * IN-PROCESS inside the mount controller (unified gRPC port 50051) — Phase 2
 * (P2). No silent simulated fallback — an unreachable service returns an
 * explicit 503 so the UI never shows fake data.
 */
'use strict';

const express = require('express');
const router = express.Router();
const { getPecGrpcClient, pecGrpcCall } = require('../grpc/client');
const { errorResponse } = require('../grpc/converters');

function mapProgress(msg) {
  return {
    progress_percent: msg.progress_percent,
    elapsed_seconds: msg.elapsed_seconds,
    remaining_seconds: msg.remaining_seconds,
    current_error_arcsec: msg.current_error_arcsec,
    peak_error_arcsec: msg.peak_error_arcsec,
    rms_error_arcsec: msg.rms_error_arcsec,
    status: msg.status,
    // Extracted harmonic amplitudes [arcsec] (sent with the final "complete"
    // message) — used by the UI spectrum chart.
    harmonics: msg.harmonics || [],
  };
}

function buildTrainingRequest(body) {
  const b = body || {};
  return {
    worm_cycle_seconds: b.worm_cycle_seconds || 638,
    num_harmonics: b.num_harmonics || 8,
    duration_cycles: b.duration_cycles || 3,
  };
}

/**
 * GET /api/pec/status
 * Returns current PEC status.
 */
router.get('/status', async (req, res) => {
  try {
    const status = await pecGrpcCall('GetPECStatus', {});
    res.json({
      enabled: status.enabled || false,
      trained: status.trained || false,
      peak_error_arcsec: status.peak_error_arcsec || 0,
      rms_error_arcsec: status.rms_error_arcsec || 0,
      num_harmonics: status.num_harmonics || 0,
      worm_cycle_seconds: status.worm_cycle_seconds || 638,
      correction_arcsec: status.correction_arcsec || 0,
      current_phase_deg: status.current_phase_deg || 0,
      last_training: status.last_training || null,
      // Chart data for the PEC tab (harmonic spectrum + PE over the worm cycle)
      harmonic_amplitudes: Array.from(status.harmonic_amplitudes || []),
      harmonic_phases: Array.from(status.harmonic_phases || []),
      error_samples: Array.from(status.error_samples || []),
      // Continuous PEC measurement session state.
      continuous_measuring: status.continuous_measuring || false,
      measured_cycles: status.measured_cycles || 0,
      total_cycles: status.total_cycles || 0,
      progress_percent: status.progress_percent || 0,
      current_error_arcsec: status.current_error_arcsec || 0,
      apply_correction: status.apply_correction || false,
    });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/enable
 * Enable or disable PEC.
 * Body: { enabled: boolean }
 */
router.post('/enable', async (req, res) => {
  try {
    const { enabled } = req.body;
    await pecGrpcCall('SetPECEnabled', { enabled: !!enabled });
    res.json({ success: true });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/correction
 * Enable/disable applying the trained PEC correction in the tracking loop.
 * Body: { enabled: boolean }
 */
router.post('/correction', async (req, res) => {
  try {
    const { enabled } = req.body;
    await pecGrpcCall('SetPECCorrectionEnabled', { enabled: !!enabled });
    res.json({ success: true, apply_correction: !!enabled });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/train/start
 * Start PEC training.
 *
 * StartTraining is a SERVER-STREAMING RPC: the service streams progress and
 * ends with a "complete" message. The proxy collects the stream and responds
 * once it finishes.
 * Body: { worm_cycle_seconds, num_harmonics, duration_cycles }
 */
router.post('/train/start', async (req, res) => {
  const request = buildTrainingRequest(req.body);

  const progress = [];
  try {
    const client = getPecGrpcClient();
    const stream = client.startTraining(request, {
      deadline: new Date(Date.now() + 300000), // 5 minutes
    });
    await new Promise((resolve, reject) => {
      stream.on('data', (msg) => progress.push(mapProgress(msg)));
      stream.on('end', resolve);
      stream.on('error', reject);
    });
    const last = progress[progress.length - 1] || {};
    res.json({
      success: last.status === 'complete',
      message: last.status === 'complete' ? 'PEC training complete' : 'PEC training finished',
      progress,
    });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/train/start-stream
 * Same as /train/start but forwards gRPC progress as newline-delimited JSON
 * (application/x-ndjson) so the web UI can update the progress bar live.
 * Body: { worm_cycle_seconds, num_harmonics, duration_cycles }
 */
router.post('/train/start-stream', (req, res) => {
  const request = buildTrainingRequest(req.body);

  res.status(200);
  res.setHeader('Content-Type', 'application/x-ndjson; charset=utf-8');
  res.setHeader('Cache-Control', 'no-cache, no-transform');
  res.setHeader('X-Accel-Buffering', 'no');
  if (typeof res.flushHeaders === 'function') res.flushHeaders();

  let finished = false;
  const finish = () => {
    if (finished) return;
    finished = true;
    if (!res.writableEnded) res.end();
  };
  const writeLine = (obj) => {
    if (finished || res.writableEnded) return;
    res.write(JSON.stringify(obj) + '\n');
  };

  let stream;
  try {
    const client = getPecGrpcClient();
    stream = client.startTraining(request, {
      deadline: new Date(Date.now() + 300000), // 5 minutes
    });
  } catch (err) {
    writeLine({ error: 'PEC service unavailable', details: err.message });
    finish();
    return;
  }

  res.on('close', () => {
    if (!finished) {
      finished = true;
      try {
        if (stream && typeof stream.cancel === 'function') stream.cancel();
      } catch (_) { /* ignore */ }
    }
  });

  stream.on('data', (msg) => writeLine(mapProgress(msg)));
  stream.on('error', (err) => {
    writeLine({ error: 'PEC service unavailable', details: err.message });
    finish();
  });
  stream.on('end', finish);
});

/**
 * POST /api/pec/train/stop
 * Stop PEC training.
 */
router.post('/train/stop', async (req, res) => {
  try {
    await pecGrpcCall('StopTraining', {});
    res.json({ success: true, message: 'PEC training stopped' });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/continuous/start
 * Start continuous PEC measurement — samples the live mount RA error in the
 * background for `duration_cycles` worm cycles. Progress is polled via
 * GET /api/pec/status.
 * Body: { worm_cycle_seconds, num_harmonics, sample_rate_hz, duration_cycles }
 */
router.post('/continuous/start', async (req, res) => {
  try {
    const b = req.body || {};
    await pecGrpcCall('StartContinuousMeasurement', {
      worm_cycle_seconds: b.worm_cycle_seconds || 638,
      num_harmonics: b.num_harmonics || 8,
      sample_rate_hz: b.sample_rate_hz || 10,
      duration_cycles: b.duration_cycles || 3,
    });
    res.json({ success: true, message: 'Continuous PEC measurement started' });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/continuous/stop
 * Stop continuous PEC measurement and compute the PEC correction curve.
 */
router.post('/continuous/stop', async (req, res) => {
  try {
    await pecGrpcCall('StopContinuousMeasurement', {});
    res.json({ success: true, message: 'Continuous PEC measurement stopped' });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/save
 * Save PEC data.
 */
router.post('/save', async (req, res) => {
  try {
    await pecGrpcCall('SavePECData', {});
    res.json({ success: true, message: 'PEC data saved' });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

/**
 * POST /api/pec/load
 * Load PEC data.
 */
router.post('/load', async (req, res) => {
  try {
    await pecGrpcCall('LoadPECData', {});
    res.json({ success: true, message: 'PEC data loaded' });
  } catch (err) {
    errorResponse(res, 503, 'PEC service unavailable', err.message);
  }
});

module.exports = router;
