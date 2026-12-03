/**
 * Object database (web.2 / TailAdmin UI).
 * Search, pagination, details, create/delete, favorites and catalogue import.
 */
const DatabaseComponent = (() => {
  'use strict';
  const { $, escapeHtml, formatRA, formatDec, formatNumber, titleCase } = Utils;

  let page = 1;
  let pageSize = 20;
  let totalCount = 0;
  let currentResults = [];
  let selected = null;
  let favorites = new Set();

  function setResult(id, text, isError) {
    const el = document.getElementById(id);
    if (!el) return;
    el.textContent = text;
    el.className = `ta-result show${isError ? ' error' : ''}`;
  }

  function currentFilters() {
    return {
      query: ($('#db-search-input')?.value || '').trim(),
      type: $('#db-type-filter')?.value || '',
      maxMagnitude: $('#db-mag-max')?.value || '',
      minMagnitude: $('#db-mag-min')?.value || '',
      sortBy: $('#db-sort-by')?.value || 'name',
      sortDescending: $('#db-sort-desc')?.checked ? 'true' : '',
      favoritesOnly: $('#db-fav-only')?.checked ? 'true' : '',
    };
  }

  async function loadObjects(nextPage) {
    if (Number.isFinite(nextPage)) page = nextPage;
    pageSize = Number($('#db-page-size')?.value) || 20;
    const f = currentFilters();
    const container = $('#db-list-content');
    if (container) container.innerHTML = '<div class="status-placeholder">Loading objects…</div>';

    try {
      let res;
      const hasFilters = f.query || f.type || f.maxMagnitude || f.minMagnitude || f.favoritesOnly;
      if (hasFilters) {
        res = await Api.searchObjects({
          query: f.query,
          objectType: f.type,
          minMagnitude: f.minMagnitude,
          maxMagnitude: f.maxMagnitude,
          favoritesOnly: f.favoritesOnly,
          limit: pageSize,
          offset: (page - 1) * pageSize,
        });
      } else {
        res = await Api.listObjects({
          page,
          pageSize,
          sortBy: f.sortBy,
          sortDescending: f.sortDescending,
          maxMagnitude: f.maxMagnitude,
          minMagnitude: f.minMagnitude,
          filterType: f.type,
        });
      }
      currentResults = (res && res.objects) || [];
      totalCount = Number(res && (res.total_count ?? res.totalCount)) || currentResults.length;
      renderList();
      updatePagination(res);
    } catch (err) {
      if (container) container.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
      const count = $('#db-list-count');
      if (count) count.textContent = '0';
    }
  }

  function typeLabel(t) {
    return t ? titleCase(String(t)) : 'Unknown';
  }

  function renderList() {
    const container = $('#db-list-content');
    if (!container) return;
    const count = $('#db-list-count');
    if (count) count.textContent = String(totalCount);
    if (!currentResults.length) {
      container.className = 'ta-empty';
      container.textContent = 'No objects found.';
      return;
    }
    container.className = 'ta-table-wrap';
    container.innerHTML = `<table class="ta-table"><thead><tr>
        <th>Name</th><th>Type</th><th>RA</th><th>Dec</th><th>Mag</th><th>Catalogue</th><th></th>
      </tr></thead><tbody>${currentResults.map((o, i) => `
        <tr data-index="${i}">
          <td><strong>${escapeHtml(o.name || o.id || '—')}</strong></td>
          <td>${escapeHtml(typeLabel(o.object_type))}</td>
          <td class="mono">${formatRA(o.ra_hours)}</td>
          <td class="mono">${formatDec(o.dec_degrees)}</td>
          <td class="mono">${o.v_magnitude != null ? formatNumber(o.v_magnitude, 2) : '—'}</td>
          <td>${escapeHtml(o.catalog_name || '—')}</td>
          <td class="text-right">${favorites.has(o.id) ? '★' : ''}</td>
        </tr>`).join('')}</tbody></table>`;

    container.querySelectorAll('tbody tr').forEach((row) => {
      row.addEventListener('click', () => {
        const obj = currentResults[Number(row.dataset.index)];
        if (obj) showDetail(obj);
      });
    });
  }

  function updatePagination(res) {
    const totalPages = Math.max(1, Math.ceil(totalCount / pageSize) || 1);
    const info = $('#db-page-info');
    if (info) info.textContent = `Page ${page} of ${totalPages} • ${totalCount} objects`;
    const prev = $('#btn-db-prev');
    const next = $('#btn-db-next');
    if (prev) prev.disabled = page <= 1;
    if (next) next.disabled = page >= totalPages;
  }

  function valueOrDash(value) {
    if (value === null || value === undefined || value === '') return '—';
    if (typeof value === 'number') return formatNumber(value, 4);
    return String(value);
  }

  async function showDetail(summary) {
    selected = summary;
    try {
      if (summary.id) {
        try {
          const res = await Api.getObject(summary.id);
          selected = (res && res.object) ? res.object : res;
        } catch (_) { /* use summary */ }
      }
      const card = $('#card-db-detail');
      const title = $('#db-detail-title');
      const content = $('#db-detail-content');
      if (!card || !content) return;
      card.style.display = '';
      if (title) title.textContent = selected.name || selected.id || 'Object';

      const fields = [
        ['Type', typeLabel(selected.object_type)],
        ['Catalogue', selected.catalog_name],
        ['Alternate names', selected.alternate_names],
        ['Constellation', selected.constellation],
        ['RA (J2000)', formatRA(selected.ra_hours)],
        ['Dec (J2000)', formatDec(selected.dec_degrees)],
        ['V magnitude', selected.v_magnitude],
        ['B magnitude', selected.b_magnitude],
        ['Spectral type', selected.spectral_type],
        ['Distance (ly)', selected.distance_ly],
        ['Angular size', selected.angular_size_arcmin],
        ['Notes', selected.notes],
      ];
      content.innerHTML = `<dl class="ta-kv">${fields
        .filter(([, v]) => v !== undefined && v !== null && v !== '')
        .map(([k, v]) => `<dt>${escapeHtml(k)}</dt><dd>${escapeHtml(k.includes('RA') ? String(v) : valueOrDash(v))}</dd>`)
        .join('')}</dl>`;
      const favBtn = $('#btn-db-fav');
      if (favBtn) favBtn.textContent = favorites.has(selected.id) ? '★ Favorited' : 'Favorite';
      card.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    } catch (err) {
      App.showToast(err.message, 'error');
    }
  }

  async function loadFavorites() {
    try {
      const res = await Api.getFavorites();
      const list = (res && (res.objects || res.favorites)) || [];
      favorites = new Set(list.map((o) => o.id || o.object_id).filter(Boolean));
    } catch (_) { /* database may be offline — ignore */ }
  }

  async function loadStats() {
    const el = $('#db-stats-content');
    if (!el) return;
    try {
      const stats = await Api.getDbStats();
      el.innerHTML = `<dl class="ta-kv">${Object.entries(stats || {})
        .filter(([, v]) => typeof v !== 'object')
        .map(([k, v]) => `<dt>${escapeHtml(titleCase(k))}</dt><dd>${escapeHtml(String(v))}</dd>`)
        .join('')}</dl>`;
    } catch (err) {
      el.innerHTML = `<div class="ta-empty">${escapeHtml(err.message)}</div>`;
    }
  }

  async function loadPresets() {
    const select = $('#db-preset-select');
    if (!select) return;
    try {
      const res = await Api.getImportPresets();
      const presets = (res && (res.presets || res)) || [];
      select.innerHTML = presets.length
        ? presets.map((p) => `<option value="${escapeHtml(p.name)}">${escapeHtml(p.label || p.name)} · ${p.size ?? ''}</option>`).join('')
        : '<option value="">No presets available</option>';
    } catch (err) {
      select.innerHTML = `<option value="">${escapeHtml(err.message)}</option>`;
    }
  }

  function bindEvents() {
    $('#btn-db-search')?.addEventListener('click', () => { page = 1; loadObjects(1); });
    $('#db-search-input')?.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); page = 1; loadObjects(1); } });
    ['db-type-filter', 'db-mag-max', 'db-mag-min', 'db-sort-by', 'db-sort-desc', 'db-fav-only', 'db-page-size']
      .forEach((id) => document.getElementById(id)?.addEventListener('change', () => { page = 1; loadObjects(1); }));

    $('#btn-db-prev')?.addEventListener('click', () => loadObjects(Math.max(1, page - 1)));
    $('#btn-db-next')?.addEventListener('click', () => loadObjects(page + 1));

    $('#btn-db-close-detail')?.addEventListener('click', () => {
      const card = $('#card-db-detail');
      if (card) card.style.display = 'none';
    });

    $('#btn-db-slew')?.addEventListener('click', () => {
      if (!selected) return;
      const raEl = $('#slew-ra');
      const decEl = $('#slew-dec');
      if (raEl) raEl.value = Number(selected.ra_hours).toFixed(6);
      if (decEl) decEl.value = Number(selected.dec_degrees).toFixed(6);
      App.switchTab('control');
      App.showToast(`Loaded ${selected.name || 'object'} into control panel.`, 'info');
    });

    $('#btn-db-fav')?.addEventListener('click', async () => {
      if (!selected || !selected.id) { App.showToast('Object has no database ID.', 'warning'); return; }
      try {
        if (favorites.has(selected.id)) {
          await Api.removeFavorite(selected.id);
          favorites.delete(selected.id);
        } else {
          await Api.addFavorite(selected.id);
          favorites.add(selected.id);
        }
        const btn = $('#btn-db-fav');
        if (btn) btn.textContent = favorites.has(selected.id) ? '★ Favorited' : 'Favorite';
        renderList();
      } catch (err) { App.showToast(err.message, 'error'); }
    });

    $('#btn-db-delete')?.addEventListener('click', async () => {
      if (!selected || !selected.id) { App.showToast('Object has no database ID.', 'warning'); return; }
      if (!window.confirm(`Delete ${selected.name || selected.id}?`)) return;
      try {
        await Api.deleteObject(selected.id);
        App.showToast('Object deleted.', 'success');
        const card = $('#card-db-detail');
        if (card) card.style.display = 'none';
        loadObjects(page);
        loadStats();
      } catch (err) { App.showToast(err.message, 'error'); }
    });

    $('#db-create-form')?.addEventListener('submit', async (e) => {
      e.preventDefault();
      const payload = {
        name: $('#db-new-name').value.trim(),
        object_type: $('#db-new-type').value,
        ra_hours: Utils.parseAngle($('#db-new-ra').value, 'ra') || 0,
        dec_degrees: Utils.parseAngle($('#db-new-dec').value, 'dec') || 0,
        v_magnitude: Number($('#db-new-mag').value) || 0,
        catalog_name: $('#db-new-catalog').value.trim(),
        constellation: $('#db-new-constellation').value.trim().toUpperCase(),
        notes: $('#db-new-notes').value.trim(),
      };
      if (!payload.name) { App.showToast('Name is required.', 'warning'); return; }
      try {
        await Api.createObject(payload);
        App.showToast('Object created.', 'success');
        e.target.reset();
        loadObjects(1);
        loadStats();
      } catch (err) { App.showToast(err.message, 'error'); }
    });

    $('#btn-db-import-preset')?.addEventListener('click', async () => {
      const name = $('#db-preset-select')?.value;
      if (!name) { App.showToast('Select a preset first.', 'warning'); return; }
      try {
        setResult('db-import-result', 'Importing preset…', false);
        const res = await Api.importPreset(name, $('#db-import-overwrite')?.checked);
        setResult('db-import-result', `Imported: ${res.imported ?? res.success ?? 0}, skipped: ${res.skipped ?? 0}, updated: ${res.updated ?? 0}`, false);
        loadObjects(1); loadStats();
      } catch (err) { setResult('db-import-result', err.message, true); }
    });

    $('#btn-db-import')?.addEventListener('click', async () => {
      const file = $('#db-import-file')?.files && $('#db-import-file').files[0];
      if (!file) { App.showToast('Choose a CSV or JSON file first.', 'warning'); return; }
      try {
        setResult('db-import-result', 'Uploading and importing…', false);
        const data = await file.text();
        const res = await Api.importCatalog({
          format: $('#db-import-format')?.value || 'CSV',
          data,
          catalog_name: $('#db-import-catalog')?.value || '',
          overwrite: !!$('#db-import-overwrite')?.checked,
        });
        setResult('db-import-result', `Imported: ${res.imported ?? 0}, skipped: ${res.skipped ?? 0}, updated: ${res.updated ?? 0}`, false);
        loadObjects(1); loadStats();
      } catch (err) { setResult('db-import-result', err.message, true); }
    });
  }

  function init() {
    bindEvents();
    loadFavorites();
    document.addEventListener('ui:tab', (e) => {
      if (e.detail === 'database') {
        if (!currentResults.length) loadObjects(1);
        loadStats();
        loadPresets();
      }
    });
  }

  return { init, loadObjects, loadStats, loadPresets };
})();
