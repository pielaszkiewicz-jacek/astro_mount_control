/**
 * Version badge — fetches /api/version and shows the mount controller's
 * build version (git describe + build date) in the shell footer.  The full
 * per-service breakdown is exposed as a tooltip.
 */
(function () {
  'use strict';

  function fmt(info) {
    if (!info || !info.version) return '—';
    var dirty = info.git_dirty ? ' (dirty)' : '';
    return info.version + dirty + ' · ' + (info.build_date || '');
  }

  function applyVersion() {
    fetch('/api/version')
      .then(function (response) { return response.json(); })
      .then(function (data) {
        var services = (data && data.services) || {};
        var mount = services.mount;
        var el = document.getElementById('app-version');
        if (el && mount && mount.version) {
          el.textContent = 'Astro Mount Controller ' + fmt(mount);
        }
        var lines = Object.keys(services).map(function (key) {
          var s = services[key];
          var commit = s.git_commit ? ' (' + s.git_commit.slice(0, 8) + ')' : '';
          return key + ': ' + fmt(s) + commit;
        });
        if (el) el.title = lines.join('\n');
      })
      .catch(function () { /* backend unavailable */ });
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', applyVersion);
  } else {
    applyVersion();
  }
})();
