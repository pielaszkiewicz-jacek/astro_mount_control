/**
 * Version Routes — build/version information of every backend service.
 *
 *   GET /api/version  — aggregate BuildInfoService.GetBuildInfo across the
 *                       controller, database and standalone services.
 *
 * The route is self-contained (loads build_info.proto directly) so it works
 * unchanged in both the legacy web/ and the web.2/ proxy.
 */
'use strict';

const path = require('path');
const express = require('express');
const grpc = require('@grpc/grpc-js');
const protoLoader = require('@grpc/proto-loader');
const config = require('../config');

const router = express.Router();

const BUILD_INFO_PROTO = path.join(__dirname, '../../../proto/build_info.proto');
const packageDefinition = protoLoader.loadSync(BUILD_INFO_PROTO, {
  keepCase: true,
  longs: String,
  enums: String,
  defaults: true,
  oneofs: true,
});
const proto = grpc.loadPackageDefinition(packageDefinition);
const BuildInfoService = proto.astro_mount.BuildInfoService;

const SERVICES = [
  { key: 'mount',     address: `${config.grpc.host}:${config.grpc.port}` },
  { key: 'database',  address: `${config.db.host}:${config.db.port}` },
  { key: 'weather',   address: `${config.weather.host}:${config.weather.port}` },
  { key: 'power',     address: `${config.power.host}:${config.power.port}` },
  { key: 'sequencer', address: `${config.sequencer.host}:${config.sequencer.port}` },
  { key: 'gps',       address: `${config.gps.host}:${config.gps.port}` },
];

function fetchBuildInfo(address) {
  return new Promise((resolve, reject) => {
    const credentials = config.ssl.enabled
      ? grpc.credentials.createSsl()
      : grpc.credentials.createInsecure();
    const client = new BuildInfoService(address, credentials);
    const deadline = new Date();
    deadline.setSeconds(deadline.getSeconds() + 3);
    client.GetBuildInfo({}, { deadline }, (error, response) => {
      client.close();
      if (error) reject(error);
      else resolve(response);
    });
  });
}

/**
 * GET /api/version
 */
router.get('/', async (req, res) => {
  const services = {};
  await Promise.all(SERVICES.map(async ({ key, address }) => {
    try {
      const info = await fetchBuildInfo(address);
      services[key] = {
        service: info.service || key,
        version: info.version || '',
        git_commit: info.git_commit || '',
        git_dirty: info.git_dirty === 'true' || info.git_dirty === true,
        build_date: info.build_date || '',
        build_timestamp: info.build_timestamp || '',
      };
    } catch (err) {
      services[key] = { service: key, version: '', error: err.message || 'unreachable' };
    }
  }));
  res.json({ services });
});

module.exports = router;
