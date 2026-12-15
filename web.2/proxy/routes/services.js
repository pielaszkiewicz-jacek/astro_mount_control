/**
 * Generic per-service configuration routes.
 *
 *   GET  /api/services               — list configurable services
 *   GET  /api/services/:name/config  — effective JSON configuration
 *   PUT  /api/services/:name/config  — validate, persist and apply JSON config
 *   POST /api/services/:name/config  — alias of PUT
 *
 * In-process services are served by the controller's aggregated
 * ServiceConfigService (port 50051). The standalone weather, power and
 * sequencer servers expose a single-service ServiceConfigService on their own
 * ports and are reached through dedicated clients.
 */
'use strict';

const express = require('express');
const router = express.Router();
const {
  serviceConfigGrpcCall,
  weatherConfigGrpcCall,
  gpsConfigGrpcCall,
  powerConfigGrpcCall,
  sequencerConfigGrpcCall,
} = require('../grpc/client');
const { errorResponse } = require('../grpc/converters');

const EXTERNAL_SERVICES = {
  weather:   { call: weatherConfigGrpcCall,   hot_reload: true,  description: 'Weather monitoring service' },
  gps:       { call: gpsConfigGrpcCall,       hot_reload: true,  description: 'GPS receiver service' },
  power:     { call: powerConfigGrpcCall,     hot_reload: true,  description: 'Power management service' },
  sequencer: { call: sequencerConfigGrpcCall, hot_reload: false, description: 'Observation sequencer' },
};

function configCallFor(service) {
  const ext = EXTERNAL_SERVICES[service];
  if (ext) return ext.call;
  return serviceConfigGrpcCall;
}

function parseConfigJson(jsonText) {
  if (!jsonText) return {};
  try {
    return JSON.parse(jsonText);
  } catch (err) {
    return { _raw: jsonText, _parse_error: err.message };
  }
}

function toResponse(service, response, scope) {
  return {
    service: response.service || service,
    config: parseConfigJson(response.json_config),
    json_config: response.json_config || '',
    config_path: response.config_path || '',
    applied: !!response.applied,
    restart_required: !!response.restart_required,
    message: response.message || '',
    scope,
  };
}

async function listControllerServices() {
  const response = await serviceConfigGrpcCall('ListServices', {});
  return (response.services || []).map(s => ({
    service: s.service,
    config_path: s.config_path || '',
    editable: s.editable !== false,
    hot_reload: !!s.hot_reload,
    enabled: s.enabled !== false,
    scope: 'controller',
  }));
}

/**
 * GET /api/services
 */
router.get('/', async (req, res) => {
  try {
    const services = await listControllerServices();
    // Add standalone services (best effort — list them even if unreachable so
    // the UI can still open their configuration page and show the error).
    for (const [name, meta] of Object.entries(EXTERNAL_SERVICES)) {
      services.push({
        service: name,
        config_path: '',
        editable: true,
        hot_reload: meta.hot_reload,
        enabled: true,
        scope: 'external',
        description: meta.description,
      });
    }
    res.json({ services });
  } catch (err) {
    errorResponse(res, 503, 'Failed to list service configurations', err.message);
  }
});

/**
 * GET /api/services/:service/config
 */
router.get('/:service/config', async (req, res) => {
  const service = req.params.service;
  try {
    const call = configCallFor(service);
    const response = await call('GetConfig', { service });
    res.json(toResponse(service, response, EXTERNAL_SERVICES[service] ? 'external' : 'controller'));
  } catch (err) {
    const status = err.code === 5 /* NOT_FOUND */ ? 404 : 503;
    errorResponse(res, status, `Failed to load configuration for '${service}'`, err.message);
  }
});

async function handleUpdate(req, res) {
  const service = req.params.service;
  try {
    const body = req.body || {};
    const hasConfigField = Object.prototype.hasOwnProperty.call(body, 'config');
    const hasJsonConfigField = Object.prototype.hasOwnProperty.call(body, 'json_config');
    let rawConfig;
    if (hasConfigField) {
      rawConfig = body.config;
    } else if (hasJsonConfigField) {
      rawConfig = body.json_config;
    } else {
      // Direct JSON object form: drop control fields from the config payload.
      const { dry_run, ...configOnly } = body;
      rawConfig = configOnly;
    }
    let jsonConfig;
    if (typeof rawConfig === 'string') {
      jsonConfig = rawConfig;
    } else {
      jsonConfig = JSON.stringify(rawConfig);
    }
    // Reject empty body early so the user gets a clear message.
    if (jsonConfig.trim() === '') {
      return errorResponse(res, 400, 'Missing configuration JSON', 'Body must contain a JSON object');
    }
    const dryRun = body.dry_run === true;
    const call = configCallFor(service);
    const response = await call('UpdateConfig', {
      service,
      json_config: jsonConfig,
      dry_run: dryRun,
    });
    const payload = toResponse(service, response, EXTERNAL_SERVICES[service] ? 'external' : 'controller');
    res.json({ success: true, ...payload });
  } catch (err) {
    const status = err.code === 3 /* INVALID_ARGUMENT */ ? 400
      : err.code === 5 /* NOT_FOUND */ ? 404
      : err.code === 7 /* PERMISSION_DENIED */ ? 403
      : 502;
    errorResponse(res, status, `Failed to update configuration for '${service}'`, err.message);
  }
}

router.put('/:service/config', handleUpdate);
router.post('/:service/config', handleUpdate);

module.exports = router;
