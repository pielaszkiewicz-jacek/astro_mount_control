/**
 * Auto-Bootstrap Orchestrator
 *
 * Implements the automatic bootstrap procedure at the proxy level (plan §7.1
 * Level 2). The C++ layer only validates preconditions and records the mode;
 * the actual slewing/measurement loop lives here so the mount can be driven
 * through the existing gRPC RPCs.
 *
 * Flow (per selected star):
 *   1. Slew to the star coordinates (SlewToCoordinates).
 *   2. Wait until the mount leaves the SLEWING state.
 *   3. Ask the operator to center the star and confirm (AWAITING_CONFIRMATION).
 *   4. Read the current mount position and add a measurement
 *      (observed = current on-sky position, expected = catalog coordinates).
 * After the requested stars have been measured the bootstrap calibration is
 * run. Optionally (proceed_to_tpoint) the same loop is repeated for TPOINT
 * measurements and TPointCalibration is run afterwards.
 */

'use strict';

const { grpcCall } = require('./grpc/client');
const builtinCatalog = require('./builtin-catalog');

// Session state machine (must stay in sync with the frontend calibration.js
// state codes and the i18n cal.auto_state.* labels).
const STATE = {
  IDLE: 0,
  SLEWING: 1,
  AWAITING_CONFIRMATION: 2,
  ADDING_MEASUREMENT: 3,
  CALIBRATING: 4,
  COMPLETED: 5,
  ERROR: 6,
  CANCELLED: 7,
  PLATE_SOLVING: 8,
};

const SLEW_POLL_INTERVAL_MS = 1000;
const SLEW_TIMEOUT_MS = 10 * 60 * 1000; // 10 minutes
const SETTLE_DELAY_MS = 2500;            // let the mount settle after slewing
// Before recording a measurement, wait until an operator correction made via
// INDI or the gamepad has physically stopped.  Otherwise the position snapshot
// can be taken while the axis is still moving, producing an inconsistent
// measurement (mount axes recorded before the star was actually centered).
const SETTLE_POLL_INTERVAL_MS = 250;
// A precise operator GOTO (issued from INDI to re-center the star) plus the
// settle time can exceed the original 10 s window, which then recorded the
// measurement while the axis was still moving.
const SETTLE_TIMEOUT_MS = 30000;
const SETTLED_RATE_DEG_PER_SEC = 0.05;
// The orchestration RPCs (slew/track/stop/calibrate) can block on CANopen SDO
// reads that occasionally exceed the default 5 s proxy deadline when the bus is
// congested; give them a generous deadline so auto-bootstrap doesn't abort with
// "4 DEADLINE_EXCEEDED".
const ORCHESTRATION_GRPC_TIMEOUT_S = 60;

let session = null;

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

function setState(s, state, message) {
  s.state = state;
  if (message !== undefined) s.stateMessage = message;
}

/**
 * Resolve a star name to { name, ra [hours], dec [degrees] } using the
 * built-in catalog. Returns null when the star cannot be resolved.
 */
function resolveStar(name) {
  const query = String(name || '').trim();
  if (!query) return null;

  const results = builtinCatalog.searchObjects({ name: query, limit: 5 });
  const objects = (results && results.objects) || [];
  // Prefer an exact name match, otherwise accept the first partial match.
  const exact = objects.find((o) =>
    (o.name || '').toLowerCase() === query.toLowerCase() ||
    (o.alternate_names || '').toLowerCase().split(',').map((s) => s.trim()).includes(query.toLowerCase())
  );
  const obj = exact || objects[0];
  // builtin-catalog formats coordinates as ra_hours / dec_degrees.
  if (obj && typeof obj.ra_hours === 'number' && typeof obj.dec_degrees === 'number') {
    return { name: obj.name || query, ra: obj.ra_hours, dec: obj.dec_degrees };
  }
  return null;
}

function readMountState() {
  return grpcCall('GetState', {});
}

/**
 * Wait until any operator correction (INDI MoveNS/MoveWE, GOTO, gamepad) has
 * finished, then return the settled mount state.  Tracking is considered
 * settled — its sidereal rate is intentional, not a correction in progress.
 */
async function waitForMountSettled(s) {
  const deadline = Date.now() + SETTLE_TIMEOUT_MS;
  let state = await readMountState();
  let prevRate1 = null;
  let prevRate2 = null;
  let stablePolls = 0;

  while (Date.now() < deadline) {
    if (s.cancelled) throw new Error('Cancelled');

    const status = String(state.status || '');
    if (status === 'ERROR') {
      throw new Error(`Mount entered ERROR state while centering ${s.currentTarget.name}`);
    }
    if (status === 'PARKED') {
      return state;
    }

    const rate1 = Math.abs(Number(state.actual_rate_axis1) || 0);
    const rate2 = Math.abs(Number(state.actual_rate_axis2) || 0);

    if (status !== 'SLEWING' && status !== 'UNKNOWN') {
      if (status === 'TRACKING') {
        // Tracking keeps the axes moving at the sidereal rate, so the rates
        // never drop to ~0.  Treat the mount as settled once the actual rates
        // have been stable across consecutive polls — an operator correction
        // made via INDI/GOTO raises them and they fall back to the tracking
        // rate when the correction finishes.
        if (prevRate1 !== null && prevRate2 !== null &&
            Math.abs(rate1 - prevRate1) <= SETTLED_RATE_DEG_PER_SEC &&
            Math.abs(rate2 - prevRate2) <= SETTLED_RATE_DEG_PER_SEC) {
          stablePolls += 1;
          if (stablePolls >= 2) return state;
        } else {
          stablePolls = 0;
        }
        prevRate1 = rate1;
        prevRate2 = rate2;
      } else if (rate1 <= SETTLED_RATE_DEG_PER_SEC && rate2 <= SETTLED_RATE_DEG_PER_SEC) {
        return state;
      }
    } else {
      // SLEWING / UNKNOWN: reset the stability window and keep polling.
      prevRate1 = null;
      prevRate2 = null;
      stablePolls = 0;
    }

    await sleep(SETTLE_POLL_INTERVAL_MS);
    state = await readMountState();
  }

  return state;
}

async function waitForSlewComplete(s) {
  const started = Date.now();

  // Phase 1 — wait until the slew actually starts. The RPC returns as soon as
  // the command is accepted, so a poll taken immediately afterwards can still
  // observe the previous IDLE/TRACKING state. Without this phase the loop
  // could return instantly and record a measurement at the previous star's
  // position, leaving the mount pointed at the wrong object after calibration.
  while (Date.now() - started < SLEW_TIMEOUT_MS) {
    if (s.cancelled) throw new Error('Cancelled');
    let status;
    try {
      const st = await readMountState();
      status = String(st.status || '');
    } catch (err) {
      // The controller may be momentarily unreachable; keep polling.
      status = '';
    }

    if (status === 'ERROR') {
      throw new Error(`Mount entered ERROR state while slewing to ${s.currentTarget.name}`);
    }
    if (status === 'SLEWING') {
      break;
    }
    await sleep(SLEW_POLL_INTERVAL_MS);
  }
  if (Date.now() - started >= SLEW_TIMEOUT_MS) {
    throw new Error(`Timed out waiting for slew to start for ${s.currentTarget.name}`);
  }

  // Phase 2 — wait until the slew finishes.
  while (Date.now() - started < SLEW_TIMEOUT_MS) {
    if (s.cancelled) throw new Error('Cancelled');
    let status;
    try {
      const st = await readMountState();
      status = String(st.status || '');
    } catch (err) {
      status = '';
    }

    if (status === 'ERROR') {
      throw new Error(`Mount entered ERROR state while slewing to ${s.currentTarget.name}`);
    }
    if (status !== 'SLEWING' && status !== 'UNKNOWN' && status !== '') {
      // Give the mechanics a moment to settle, then re-verify the state before
      // proceeding.  An operator correction issued from INDI right after the
      // orchestrated slew can briefly re-enter SLEWING; recording a measurement
      // during that correction produced an inconsistent position and a
      // calibration failure.
      await sleep(SETTLE_DELAY_MS);
      let confirmStatus = '';
      try {
        confirmStatus = String((await readMountState()).status || '');
      } catch (err) {
        confirmStatus = '';
      }
      if (confirmStatus === 'SLEWING') continue;
      if (confirmStatus === 'ERROR') {
        throw new Error(`Mount entered ERROR state while slewing to ${s.currentTarget.name}`);
      }
      return;
    }
    await sleep(SLEW_POLL_INTERVAL_MS);
  }
  throw new Error(`Timed out waiting for slew to ${s.currentTarget.name}`);
}

function waitForConfirmation(s) {
  return new Promise((resolve, reject) => {
    s.confirm = { resolve, reject };
  });
}

async function addMeasurement(s, observedOverride) {
  const target = s.currentTarget;
  setState(s, STATE.ADDING_MEASUREMENT, `Dodawanie pomiaru: ${target.name}`);

  const st = await waitForMountSettled(s);
  const observedRa = observedOverride && typeof observedOverride.ra === 'number'
    ? observedOverride.ra
    : (typeof st.current_ra === 'number' ? st.current_ra : 0);
  const observedDec = observedOverride && typeof observedOverride.dec === 'number'
    ? observedOverride.dec
    : (typeof st.current_dec === 'number' ? st.current_dec : 0);
  const mountHa = typeof st.telescope_axis1 === 'number' ? st.telescope_axis1 : 0;
  const mountDec = typeof st.telescope_axis2 === 'number' ? st.telescope_axis2 : 0;

  if (s.phase === 'BOOTSTRAP') {
    await grpcCall('AddBootstrapMeasurement', {
      observed: { ra: observedRa, dec: observedDec },
      expected: { ra: target.ra, dec: target.dec },
      mount_position: { axis1: mountHa, axis2: mountDec },
      observed_is_absolute: !!observedOverride,
    });
  } else {
    await grpcCall('AddTPointMeasurement', {
      observed: { ra: observedRa, dec: observedDec },
      expected: { ra: target.ra, dec: target.dec },
      mount_position: { axis1: mountHa, axis2: mountDec },
    });
  }

  s.measurements.push({ name: target.name });
  s.progress = Math.min(90, Math.round((s.measurements.length / Math.max(1, s.targetCount)) * 90));
}

async function ensureMode(s) {
  const status = await grpcCall('GetBootstrapStatus', {});
  const encoderAbsolute = !!(status && status.encoder_type_absolute);
  // AUTOMATIC requires absolute encoders (or a prior calibration reference);
  // HYBRID is the safe choice for incremental encoders and still allows the
  // automatic slew/measure loop below. Plate solving provides an absolute
  // reference, so it also permits AUTOMATIC mode.
  const mode = s.plateSolve || encoderAbsolute ? 2 : 1;
  await grpcCall('SetBootstrapMode', { mode });
  s.mode = mode;
}

async function plateSolveField(s) {
  // Lazily require the plate solver so the dependency is only pulled in when
  // full automation is actually requested.
  const { solveField } = require('./plate-solver');
  setState(s, STATE.PLATE_SOLVING, `Plate solving: ${s.currentTarget.name}`);

  const st = await readMountState();
  const hint = {
    ra_hours: typeof st.current_ra === 'number' ? st.current_ra : s.currentTarget.ra,
    dec_degrees: typeof st.current_dec === 'number' ? st.current_dec : s.currentTarget.dec,
  };
  return solveField(hint);
}

/**
 * Ensure the controller has a valid Home reference frame before the first
 * slew.  CANopen drives with incremental counters reject absolute moves until
 * Home() establishes the frame, and the `homed` flag is intentionally not
 * persisted across restarts (the drive counter is the physical reference).
 * The bootstrap fit derives the sky orientation from the measurements, so
 * zeroing the current physical position (axis1=axis2=0) is a valid arbitrary
 * anchor and does not move the mount.
 */
async function ensureHomeReference(s) {
  let st = await readMountState();

  const initialStatus = String(st.status || '');
  // An ACTIVE TRACKING session must NEVER be terminated by this automatic
  // orchestration client.  Doing so turned the operator's ongoing tracking into
  // a silent "status = IDLE" (the mount stopped tracking with no operator
  // action).  Abort the calibration instead and let the operator decide.
  if (initialStatus === 'TRACKING') {
    throw new Error(
      'Montaż aktualnie śledzi obiekt (TRACKING) — zatrzymaj śledzenie przyciskiem ' +
      'Stop przed uruchomieniem kalibracji. Automatyczna kalibracja nie przerywa ' +
      'aktywnej sesji śledzenia.'
    );
  }
  // Home() is only accepted from IDLE/ERROR.  A leftover SLEW (not tracking)
  // from before a restart is safe to stop before establishing the frame.
  if (initialStatus === 'SLEWING') {
    s.stateMessage = 'Zatrzymywanie ruchu przed kalibracją...';
    try {
      await grpcCall('Stop', {}, ORCHESTRATION_GRPC_TIMEOUT_S);
    } catch (err) {
      throw new Error(`Nie udało się zatrzymać montażu przed kalibracją: ${err.message}`);
    }
    for (let i = 0; i < 40; i += 1) {
      st = await readMountState();
      const status = String(st.status || '');
      if (status !== 'SLEWING' && status !== 'TRACKING') break;
      await sleep(250);
    }
  }

  // A parked mount must be unparked first, otherwise Home() is rejected.
  if (String(st.status || '') === 'PARKED') {
    s.stateMessage = 'Unpark przed kalibracją...';
    try {
      await grpcCall('Unpark', {}, ORCHESTRATION_GRPC_TIMEOUT_S);
    } catch (err) {
      throw new Error(`Nie udało się odparkować montażu przed kalibracją: ${err.message}`);
    }
    for (let i = 0; i < 40; i += 1) {
      st = await readMountState();
      if (String(st.status || '') !== 'PARKED') break;
      await sleep(250);
    }
  }

  if (st.homed) return;

  // home_required is computed by the controller: true only for a CANopen drive
  // with incremental counters and no absolute encoder reference.  Absolute
  // encoders or non-CANopen HALs do not need (and must not get) an auto-Home.
  if (!st.home_required) return;

  s.stateMessage = 'Ustawianie referencji Home (montaż nie był zhomesowany)...';
  let lastError = null;
  // The drive PDO cache can still read 0 right after startup, which Home()
  // rejects as stale; retry briefly until the position feedback refreshes.
  for (let attempt = 1; attempt <= 20; attempt += 1) {
    if (s.cancelled) throw new Error('Cancelled');
    try {
      await grpcCall('Home', { axis1: 0, axis2: 0 }, ORCHESTRATION_GRPC_TIMEOUT_S);
      const after = await readMountState();
      if (after.homed) {
        s.stateMessage = 'Referencja Home ustawiona — kontynuacja kalibracji';
        return;
      }
      lastError = new Error('kontroler nadal raportuje homed=false');
    } catch (err) {
      lastError = err;
    }
    await sleep(500);
  }
  throw new Error(
    'Montaż nie ma ustawionej referencji Home, a automatyczne ustawienie nie powiodło się' +
    (lastError ? `: ${lastError.message}` : '') +
    '. Użyj przycisku Home i uruchom kalibrację ponownie.'
  );
}

async function runSlewMeasureLoop(s) {
  for (let i = 0; i < s.stars.length; i += 1) {
    if (s.cancelled) return;
    s.currentIndex = i;
    s.currentTarget = s.stars[i];

    const phaseLabel = s.phase === 'BOOTSTRAP' ? 'Bootstrap' : 'TPOINT';
    setState(s, STATE.SLEWING, `${phaseLabel}: slew do ${s.currentTarget.name}`);
    try {
      await grpcCall('SlewToCoordinates', { ra: s.currentTarget.ra, dec: s.currentTarget.dec }, ORCHESTRATION_GRPC_TIMEOUT_S);
    } catch (err) {
      let hint = '';
      try {
        const st2 = await readMountState();
        if (!st2.homed) {
          hint = ' (brak referencji Home — ustaw Home i spróbuj ponownie)';
        }
      } catch (_) { /* keep the original error message */ }
      throw new Error(
        `${phaseLabel}: nie udało się rozpocząć slewu do ${s.currentTarget.name}: ${err.message}${hint}`
      );
    }
    await waitForSlewComplete(s);

    if (s.autoTrackAfterSlew) {
      // Enter tracking so the target stays centered while the operator
      // centers it / the plate solver captures the field.
      await grpcCall('TrackObject', { ra: s.currentTarget.ra, dec: s.currentTarget.dec }, ORCHESTRATION_GRPC_TIMEOUT_S);
    }

    if (s.plateSolve) {
      const solved = await plateSolveField(s);
      await addMeasurement(s, solved);
    } else {
      setState(
        s,
        STATE.AWAITING_CONFIRMATION,
        `Wycentruj ${s.currentTarget.name} i potwierdź pomiar (${phaseLabel})`
      );
      await waitForConfirmation(s);
      await addMeasurement(s);
    }
  }
}

async function runLoop(s) {
  try {
    // A CANopen mount must have a Home frame before any absolute slew.  The
    // reference is not persisted across restarts, so establish it here instead
    // of failing the first SlewToCoordinates with "Failed to start slew".
    await ensureHomeReference(s);
    await ensureMode(s);

    // Start from a clean measurement set.  Stale measurements left behind by a
    // previous aborted run (for example the extra measurement an INDI Sync used
    // to append) would otherwise be included in this session's Wahba/SVD fit
    // and could make it ill-conditioned.
    await grpcCall('ClearBootstrapMeasurements', {}, ORCHESTRATION_GRPC_TIMEOUT_S);

    // Register the session with the controller.  While active, INDI
    // Sync / BOOTSTRAP_CALIBRATION are ignored so an operator correction made
    // from INDI (e.g. a Sync after centering) cannot inject an extra
    // measurement or recalibrate mid-session.  The Web UI confirmation below
    // records the corrected mount position itself.
    await grpcCall('BeginAutomaticBootstrap', {
      target_star_names: s.stars.map((star) => star.name),
      min_measurements: s.minMeasurements,
      max_alignment_error_arcsec: s.maxAlignmentErrorArcsec,
      proceed_to_tpoint: s.proceedToTpoint,
    }, ORCHESTRATION_GRPC_TIMEOUT_S);

    s.phase = 'BOOTSTRAP';
    s.targetCount = Math.max(s.minMeasurements, s.stars.length);
    await runSlewMeasureLoop(s);

    // Stop any active tracking before calibration.  The C++ guard (§4.3)
    // rejects RunBootstrapCalibration while the mount is TRACKING, and the
    // per-star TrackObject (auto_track_after_slew) leaves the mount tracking
    // after the last measurement — otherwise the RPC fails with a misleading
    // "need at least 2 measurements" error.
    await grpcCall('Stop', {}, ORCHESTRATION_GRPC_TIMEOUT_S);
    setState(s, STATE.CALIBRATING, 'Uruchamianie kalibracji bootstrap...');
    const bootstrapResult = await grpcCall('RunBootstrapCalibration', {}, ORCHESTRATION_GRPC_TIMEOUT_S);
    s.bootstrapResult = bootstrapResult;
    // Do not report success when the C++ fit was rejected (e.g. nearly
    // collinear stars or too few measurements).  Previously the failure was
    // silently swallowed and the UI showed "completed successfully".
    if (!bootstrapResult || bootstrapResult.success === false) {
      const reason = bootstrapResult && bootstrapResult.error_message
        ? bootstrapResult.error_message
        : 'Kalibracja bootstrap nie powiodła się — sprawdź rozkład gwiazd i liczbę pomiarów';
      throw new Error(reason);
    }

    if (s.proceedToTpoint && !s.cancelled) {
      s.phase = 'TPOINT';
      // Collect a TPOINT pass over the same stars, then fit the model.
      await runSlewMeasureLoop(s);

      await grpcCall('Stop', {}, ORCHESTRATION_GRPC_TIMEOUT_S);
      setState(s, STATE.CALIBRATING, 'Uruchamianie kalibracji TPOINT...');
      await grpcCall('RunTPointCalibration', {}, ORCHESTRATION_GRPC_TIMEOUT_S);
    }

    if (s.cancelled) {
      setState(s, STATE.CANCELLED, 'Anulowano auto-bootstrap');
      return;
    }

    // Optionally start tracking the last measured target after calibration.
    // This is best-effort: the C++ RunBootstrapCalibration already auto-tracks
    // the last target when the controller's `auto_track_after_calibration` is
    // enabled, so a transient failure here (e.g. a race with that C++ auto-track
    // on the last object, Polaris) must not fail the whole auto-bootstrap.
    if (s.autoTrackAfterCalibration && s.currentTarget) {
      try {
        await grpcCall('TrackObject', { ra: s.currentTarget.ra, dec: s.currentTarget.dec });
      } catch (err) {
        // eslint-disable-next-line no-console
        console.warn('[auto-bootstrap] final TrackObject failed (non-fatal):', err.message);
      }
    }

    s.progress = 100;
    setState(s, STATE.COMPLETED, 'Auto-bootstrap zakończony pomyślnie');
  } catch (err) {
    if (s.cancelled) {
      setState(s, STATE.CANCELLED, 'Anulowano auto-bootstrap');
    } else {
      s.errorMessage = err.message || String(err);
      setState(s, STATE.ERROR, `Błąd auto-bootstrap: ${s.errorMessage}`);
    }
  } finally {
    s.confirm = null;
    // Always release the controller-side session lease (best-effort).  The
    // controller also expires the flag after inactivity and clears it on a
    // successful calibration, so a proxy crash cannot leave Sync disabled.
    try {
      await grpcCall('FinishAutomaticBootstrap', {}, ORCHESTRATION_GRPC_TIMEOUT_S);
    } catch (err) {
      // eslint-disable-next-line no-console
      console.warn('[auto-bootstrap] FinishAutomaticBootstrap failed (non-fatal):', err.message);
    }
  }
}

/**
 * Start a new auto-bootstrap session.
 * @param {object} options - { target_star_names, min_measurements,
 *                              max_alignment_error_arcsec, proceed_to_tpoint,
 *                              plate_solve }
 */
function start(options = {}) {
  if (session && ![STATE.COMPLETED, STATE.ERROR, STATE.CANCELLED].includes(session.state)) {
    throw new Error('Auto-bootstrap jest już uruchomiony');
  }

  const names = Array.isArray(options.target_star_names) ? options.target_star_names : [];
  const stars = [];
  for (const name of names) {
    const star = resolveStar(name);
    if (!star) throw new Error(`Nie znaleziono gwiazdy: ${name}`);
    stars.push(star);
  }

  const minMeasurements = Math.max(3, Number(options.min_measurements) || 3);
  if (stars.length < minMeasurements) {
    throw new Error(`Wymagane co najmniej ${minMeasurements} gwiazd, podano ${stars.length}`);
  }

  session = {
    state: STATE.IDLE,
    stateMessage: 'Rozpoczynanie...',
    stars,
    minMeasurements,
    maxAlignmentErrorArcsec: Number(options.max_alignment_error_arcsec) || 60.0,
    proceedToTpoint: !!options.proceed_to_tpoint,
    plateSolve: !!options.plate_solve,
    autoTrackAfterSlew: !!options.auto_track_after_slew,
    autoTrackAfterCalibration: !!options.auto_track_after_calibration,
    phase: 'BOOTSTRAP',
    mode: 0,
    measurements: [],
    targetCount: Math.max(minMeasurements, stars.length),
    currentIndex: 0,
    currentTarget: null,
    progress: 0,
    errorMessage: '',
    bootstrapResult: null,
    cancelled: false,
    confirm: null,
  };

  // Run asynchronously; the client polls GET /auto-status for progress.
  runLoop(session).catch(() => {});

  return { success: true, message: 'Automatic bootstrap started' };
}

/**
 * Public status snapshot for the auto-status endpoint.
 */
function getStatus() {
  if (!session) {
    return {
      state: STATE.IDLE,
      state_message: '',
      current_target_star: '',
      measurements_collected: 0,
      measurements_target: 0,
      progress_percent: 0,
      error_message: '',
      awaiting_confirmation: false,
    };
  }

  return {
    state: session.state,
    state_message: session.stateMessage || '',
    current_target_star: session.currentTarget ? session.currentTarget.name : '',
    measurements_collected: session.measurements.length,
    measurements_target: session.targetCount,
    progress_percent: Math.round(session.progress || 0),
    error_message: session.errorMessage || '',
    awaiting_confirmation: session.state === STATE.AWAITING_CONFIRMATION,
  };
}

/**
 * Operator confirms that the current star is centered. Triggers the pending
 * measurement step in the running session.
 */
function confirmMeasurement() {
  if (!session) throw new Error('Brak aktywnej sesji auto-bootstrap');
  if (session.state !== STATE.AWAITING_CONFIRMATION) {
    throw new Error('Auto-bootstrap nie oczekuje na potwierdzenie pomiaru');
  }
  const confirm = session.confirm;
  if (!confirm || typeof confirm.resolve !== 'function') {
    throw new Error('Brak oczekującego potwierdzenia pomiaru');
  }
  session.confirm = null;
  confirm.resolve();
  return { success: true };
}

/**
 * Cancel the running session (safe to call at any time).
 */
function cancel() {
  if (!session) return { success: true };
  session.cancelled = true;
  const confirm = session.confirm;
  if (confirm && typeof confirm.reject === 'function') {
    session.confirm = null;
    confirm.reject(new Error('Cancelled'));
  }
  return { success: true, message: 'Cancellation requested' };
}

module.exports = {
  STATE,
  start,
  getStatus,
  confirmMeasurement,
  cancel,
};
