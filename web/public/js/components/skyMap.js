/**
 * Astronomical Mount Controller - Sky Map Component (d3-celestial)
 *
 * Interactive sky map using d3-celestial. The object source is selectable
 * between the controller's local database and d3-celestial's built-in data.
 * Features: click-to-inspect popup with slew/track actions, type filtering,
 * object search, a telescope position indicator (shown only when calibrated),
 * one-click centring on the telescope, and a maximise (fullscreen) toggle.
 *
 * View modes map onto d3-celestial projections:
 *   - "equatorial": full-sky equirectangular RA/Dec chart (hidden in the UI),
 *   - "polar":      orthographic view centred on the north celestial pole,
 *   - "horizontal": orthographic view centred on the local zenith (default).
 */

const SkyMapComponent = (() => {
  'use strict';

  const CONTAINER_ID = 'skymap-container';
  const DATAPATH = 'vendor/d3-celestial/data/';
  const MAX_MAG = 16;
  const PAGE_SIZE = 30000;
  const MAX_OBJECTS = 180000;
  const MOUNT_POLL_MS = 2000;

  // Database object colours follow d3-celestial's own palette: every service
  // type is mapped to the library's DSO symbol code, and the colour itself is
  // read from the live library (Celestial.color / Celestial.starColor) so the
  // database markers match the built-in catalogue symbols exactly.
  const LIBRARY_TYPE_CODES = {
    UNKNOWN_TYPE:         'pos',
    STAR:                 'star',
    DOUBLE_STAR:          'star',
    VARIABLE_STAR:        'star',
    STAR_CLUSTER_OPEN:    'oc',
    STAR_CLUSTER_GLOBULAR:'gc',
    PLANETARY_NEBULA:     'pn',
    DIFFUSE_NEBULA:       'en',
    EMISSION_NEBULA:      'en',
    REFLECTION_NEBULA:    'rn',
    DARK_NEBULA:          'dn',
    GALAXY_SPIRAL:        's',
    GALAXY_ELLIPTICAL:    'e',
    GALAXY_IRREGULAR:     'i',
    GALAXY_LENTICULAR:    's0',
    QUASAR:               'pos',
    SUPERNOVA_REMNANT:    'snr',
    PLANET:               'pos',
    DWARF_PLANET:         'pos',
    MOON:                 'pos',
    ASTEROID:             'pos',
    COMET:                'pos',
    SATELLITE:            'pos',
    EXOPLANET:            'pos',
    ARTIFICIAL_SATELLITE: 'pos',
    SPACE_DEBRIS:         'pos',
  };

  // d3-celestial defaults (celestial.min.js → dsos.symbols + stars.style),
  // used only before the library exposes its live palette.
  const LIBRARY_COLOR_FALLBACKS = {
    star: '#ffffff',
    gg: '#ff0000', g: '#ff0000', s: '#ff0000', s0: '#ff0000',
    sd: '#ff0000', e: '#ff0000', i: '#ff0000',
    oc: '#ff9900', gc: '#ff9900',
    en: '#ff00cc', bn: '#ff00cc', sfr: '#cc00ff',
    rn: '#0000ff', pn: '#00cccc', snr: '#ff00cc',
    dn: '#999999', pos: '#cccccc',
  };
  const DEFAULT_COLOR = '#cccccc';

  // Red/night-vision palette applied to database markers, the telescope marker
  // and the legend when the red theme is active.  Everything stays in the red
  // end of the spectrum to preserve dark adaptation, but a few distinct hues
  // keep the object categories distinguishable.
  const NIGHT_CODE_COLORS = {
    star: '#ff8a7a',
    gg: '#ff5f5f', g: '#ff5f5f', s: '#ff5f5f', s0: '#ff5f5f',
    sd: '#ff5f5f', e: '#ff5f5f', i: '#ff5f5f',
    oc: '#ff9e5c', gc: '#ff9e5c',
    en: '#ff7ab8', bn: '#ff7ab8', sfr: '#ff7ab8',
    rn: '#ff7ab8', pn: '#ff7ab8', snr: '#ff7ab8',
    dn: '#c77b7b', pos: '#ffb39a',
  };
  const NIGHT_DEFAULT_COLOR = '#ff9a80';
  const NIGHT_TELESCOPE_COLOR = '#ff5f5f';

  // Marker shapes for database objects by type (standard sky-map conventions).
  const TYPE_SHAPES = {
    UNKNOWN_TYPE: 'dot',
    STAR: 'dot',
    DOUBLE_STAR: 'double',
    VARIABLE_STAR: 'circle',
    STAR_CLUSTER_OPEN: 'open-circle',
    STAR_CLUSTER_GLOBULAR: 'circle-cross',
    PLANETARY_NEBULA: 'circle-dot',
    DIFFUSE_NEBULA: 'square',
    DARK_NEBULA: 'square',
    EMISSION_NEBULA: 'square',
    REFLECTION_NEBULA: 'square',
    GALAXY_SPIRAL: 'ellipse',
    GALAXY_ELLIPTICAL: 'ellipse',
    GALAXY_IRREGULAR: 'ellipse',
    GALAXY_LENTICULAR: 'ellipse',
    QUASAR: 'diamond',
    SUPERNOVA_REMNANT: 'ring',
    PLANET: 'diamond',
    DWARF_PLANET: 'diamond',
    MOON: 'circle',
    ASTEROID: 'cross',
    COMET: 'cross',
    SATELLITE: 'cross',
    EXOPLANET: 'diamond',
    ARTIFICIAL_SATELLITE: 'cross',
    SPACE_DEBRIS: 'cross',
  };
  const DEFAULT_SHAPE = 'dot';

  // Extended (non-stellar) object types whose marker size follows their
  // apparent angular size rather than their magnitude.
  const EXTENDED_TYPES = new Set([
    'STAR_CLUSTER_OPEN',
    'STAR_CLUSTER_GLOBULAR',
    'PLANETARY_NEBULA',
    'DIFFUSE_NEBULA',
    'DARK_NEBULA',
    'EMISSION_NEBULA',
    'REFLECTION_NEBULA',
    'GALAXY_SPIRAL',
    'GALAXY_ELLIPTICAL',
    'GALAXY_IRREGULAR',
    'GALAXY_LENTICULAR',
    'SUPERNOVA_REMNANT',
  ]);

  // Stellar point sources use the d3-celestial star sizing law instead of the
  // deep-sky symbol sizing law.
  const STAR_LIKE_TYPES = new Set(['STAR', 'DOUBLE_STAR', 'VARIABLE_STAR']);

  // Friendly labels for database object types.
  const TYPE_LABELS = {
    UNKNOWN_TYPE: 'Unknown',
    STAR: 'Star',
    DOUBLE_STAR: 'Double Star',
    VARIABLE_STAR: 'Variable Star',
    STAR_CLUSTER_OPEN: 'Open Cluster',
    STAR_CLUSTER_GLOBULAR: 'Globular Cluster',
    PLANETARY_NEBULA: 'Planetary Nebula',
    DIFFUSE_NEBULA: 'Diffuse Nebula',
    DARK_NEBULA: 'Dark Nebula',
    EMISSION_NEBULA: 'Emission Nebula',
    REFLECTION_NEBULA: 'Reflection Nebula',
    GALAXY_SPIRAL: 'Spiral Galaxy',
    GALAXY_ELLIPTICAL: 'Elliptical Galaxy',
    GALAXY_IRREGULAR: 'Irregular Galaxy',
    GALAXY_LENTICULAR: 'Lenticular Galaxy',
    QUASAR: 'Quasar',
    SUPERNOVA_REMNANT: 'Supernova Remnant',
    PLANET: 'Planet',
    DWARF_PLANET: 'Dwarf Planet',
    MOON: 'Moon',
    ASTEROID: 'Asteroid',
    COMET: 'Comet',
    SATELLITE: 'Satellite',
    EXOPLANET: 'Exoplanet',
    ARTIFICIAL_SATELLITE: 'Artificial Satellite',
    SPACE_DEBRIS: 'Space Debris',
  };

  // Friendly labels for d3-celestial DSO type codes.
  const DSO_TYPE_LABELS = {
    gg: 'Galaxy Cluster', g: 'Galaxy', s: 'Spiral Galaxy', s0: 'Lenticular Galaxy',
    sd: 'Dwarf Galaxy', e: 'Elliptical Galaxy', i: 'Irregular Galaxy',
    oc: 'Open Cluster', gc: 'Globular Cluster', en: 'Emission Nebula',
    bn: 'Bright Nebula', sfr: 'Star Forming Region', rn: 'Reflection Nebula',
    pn: 'Planetary Nebula', snr: 'Supernova Remnant', dn: 'Dark Nebula', pos: 'Marker',
  };

  // Type filter categories (checkboxes shown in the Types dropdown).
  const TYPE_CATEGORIES = [
    { key: 'star', label: 'Stars', types: ['STAR'] },
    { key: 'double_star', label: 'Double Stars', types: ['DOUBLE_STAR'] },
    { key: 'variable_star', label: 'Variable Stars', types: ['VARIABLE_STAR'] },
    { key: 'open_cluster', label: 'Open Clusters', types: ['STAR_CLUSTER_OPEN'] },
    { key: 'globular_cluster', label: 'Globular Clusters', types: ['STAR_CLUSTER_GLOBULAR'] },
    { key: 'nebula', label: 'Nebulae & Remnants', types: ['PLANETARY_NEBULA', 'DIFFUSE_NEBULA', 'DARK_NEBULA', 'EMISSION_NEBULA', 'REFLECTION_NEBULA', 'SUPERNOVA_REMNANT'] },
    { key: 'galaxy', label: 'Galaxies & Quasars', types: ['GALAXY_SPIRAL', 'GALAXY_ELLIPTICAL', 'GALAXY_IRREGULAR', 'GALAXY_LENTICULAR', 'QUASAR'] },
    { key: 'solar_system', label: 'Solar System', types: ['PLANET', 'DWARF_PLANET', 'MOON', 'ASTEROID', 'COMET', 'EXOPLANET'] },
    { key: 'other', label: 'Other', types: ['SATELLITE', 'ARTIFICIAL_SATELLITE', 'SPACE_DEBRIS', 'UNKNOWN_TYPE'] },
  ];

  // Representative marker shapes shown in the legend for each filter category.
  const CATEGORY_SHAPES = {
    star: ['dot'],
    double_star: ['double'],
    variable_star: ['circle'],
    open_cluster: ['open-circle'],
    globular_cluster: ['circle-cross'],
    nebula: ['circle-dot', 'square', 'ring'],
    galaxy: ['ellipse', 'diamond'],
    solar_system: ['diamond', 'circle', 'cross'],
    other: ['cross', 'dot'],
  };

  // ─── State ────────────────────────────────────────────────────────────
  let containerEl = null;
  let panelEl = null;
  let popupEl = null;
  let sourceEl = null;
  let searchInputEl = null;
  let searchBtnEl = null;
  let typesToggleEl = null;
  let typesMenuEl = null;
  let centerMountBtnEl = null;
  let maximizeBtnEl = null;
  let refreshBtnEl = null;
  let zoomInBtnEl = null;
  let zoomOutBtnEl = null;
  let zoomResetBtnEl = null;
  let legendEl = null;

  let starNames = {};
  let objects = [];
  let displayObjects = [];
  let initialized = false;
  let mapCreated = false;
  // Observer view is recentred once the real site coordinates are known.
  let observerCentered = false;
  let pointerDownPos = null;
  let selectedObject = null;
  let mountTimer = null;

  // Observer (local zenith) view is the default; the RA/Dec mode button is
  // hidden for end users but the mode itself is kept for internal use.
  let viewMode = 'horizontal';
  let source = 'database';
  let location = { latitude: 52.0, longitude: 21.0 };
  let mountRaHours = null;
  let mountDecDeg = null;

  const visibleCategories = new Set(TYPE_CATEGORIES.map((c) => c.key));

  // ─── Astronomy helpers ────────────────────────────────────────────────
  function currentJulianDate() { return Date.now() / 86400000.0 + 2440587.5; }
  function gmstHours(jd) {
    const d = jd - 2451545.0;
    const g = 18.697374558 + 24.06570982441908 * d;
    return ((g % 24) + 24) % 24;
  }
  function lstHours(jd, longitudeDeg) {
    return ((gmstHours(jd) + longitudeDeg / 15.0) % 24 + 24) % 24;
  }

  // Precess J2000 catalog coordinates to the current epoch (mean of date) so
  // the slew/track target matches the controller's apparent-frame pipeline.
  // The INDI and ASCOM drivers do exactly this before SlewToCoordinates; the
  // controller computes HA = LST − RA and applies no precession itself.
  // IAU 1976 precession angles — accurate to well under an arcsecond for the
  // epochs of the bundled catalogues (J2000 ± 100 years).
  function j2000ToJNow(raHours, decDeg) {
    const ra = raHours * 15.0 * Math.PI / 180.0;
    const dec = decDeg * Math.PI / 180.0;
    const jd = Date.now() / 86400000.0 + 2440587.5;
    const T = (jd - 2451545.0) / 36525.0;
    const as2rad = Math.PI / (180.0 * 3600.0);

    const zeta = (2306.2181 + (0.30188 + 0.017998 * T) * T) * T * as2rad;
    const z = (2306.2181 + (1.09468 + 0.018203 * T) * T) * T * as2rad;
    const theta = (2004.3109 - (0.42665 + 0.041833 * T) * T) * T * as2rad;

    const A = Math.cos(dec) * Math.sin(ra + zeta);
    const B = Math.cos(theta) * Math.cos(dec) * Math.cos(ra + zeta) -
              Math.sin(theta) * Math.sin(dec);
    const C = Math.sin(theta) * Math.cos(dec) * Math.cos(ra + zeta) +
              Math.cos(theta) * Math.sin(dec);

    let raNow = Math.atan2(A, B) + z;
    raNow = ((raNow * 180.0 / Math.PI / 15.0) % 24.0 + 24.0) % 24.0;
    const decNow = Math.asin(Math.max(-1.0, Math.min(1.0, C))) * 180.0 / Math.PI;
    return { ra: raNow, dec: decNow };
  }

  // ─── Data loading ─────────────────────────────────────────────────────
  async function loadStarNames() {
    try {
      const res = await fetch(DATAPATH + 'starnames.json');
      starNames = await res.json();
    } catch (err) {
      console.warn('[SkyMap] Failed to load star names:', err);
    }
  }

  async function loadObjects() {
    try {
      let all = [];
      let page = 1;
      while (all.length < MAX_OBJECTS) {
        const result = await Api.listObjects({ page, pageSize: PAGE_SIZE, maxMagnitude: MAX_MAG });
        const batch = Array.isArray(result && result.objects) ? result.objects : [];
        if (batch.length === 0) break;
        all = all.concat(batch);
        const total = Number(result && result.total_count);
        if (Number.isFinite(total) && all.length >= total) break;
        if (batch.length < PAGE_SIZE) break;
        page += 1;
      }
      objects = all;
      displayObjects = all;
    } catch (err) {
      console.warn('[SkyMap] Failed to load database objects:', err);
    }
    redrawMap();
  }

  async function loadMountState() {
    try {
      const status = await Api.getStatus();
      if (status && status.location) {
        location = {
          latitude: Number(status.location.latitude) || 0,
          longitude: Number(status.location.longitude) || 0,
        };
      }
      mountRaHours = (typeof status.current_ra === 'number') ? status.current_ra : null;
      mountDecDeg = (typeof status.current_dec === 'number') ? status.current_dec : null;
    } catch (err) {
      console.warn('[SkyMap] Failed to read mount status:', err);
    }
    // The default Observer view is built before the controller reports its
    // location. Recentre it once on the first successful status response so
    // the zenith matches the actual observing site.
    if (viewMode === 'horizontal' && mapCreated && !observerCentered &&
        typeof Celestial !== 'undefined' && typeof Celestial.rotate === 'function') {
      observerCentered = true;
      Celestial.rotate({ center: centerForMode() });
    }
    updateCenterButton();
    redrawMap();
  }

  function startMountPolling() {
    loadMountState();
    mountTimer = setInterval(loadMountState, MOUNT_POLL_MS);
  }

  // ─── d3-celestial configuration ───────────────────────────────────────
  function isNightTheme() {
    return typeof document !== 'undefined' &&
           document.body.classList.contains('red-theme');
  }
  function projectionForMode() {
    return viewMode === 'equatorial' ? 'equirectangular' : 'orthographic';
  }
  function centerForMode() {
    if (viewMode === 'polar') return [0, 90, 0];
    if (viewMode === 'horizontal') {
      const lst = lstHours(currentJulianDate(), location.longitude);
      return [lst * 15.0, location.latitude, 0];
    }
    return [0, 0, 0];
  }

  function buildConfig() {
    const libraryObjects = source === 'library';
    const night = isNightTheme();
    return {
      container: CONTAINER_ID,
      width: 0,
      datapath: DATAPATH,
      projection: projectionForMode(),
      projectionRatio: null,
      transform: 'equatorial',
      center: centerForMode(),
      interactive: true,
      controls: false,
      disableAnimations: true,
      zoomlevel: 1,
      zoomextend: 12,
      adaptable: true,
      orientationfixed: true,
      form: false,
      location: false,
      settimezone: false,
      lang: '',
      culture: 'iau',
      background: night
        ? { fill: '#140404', stroke: '#3a1616', opacity: 1, width: 1 }
        : { fill: '#0a0c18', stroke: '#182138', opacity: 1, width: 1 },
      stars: {
        show: libraryObjects, limit: 7, colors: !night,
        style: { fill: night ? '#ff9a85' : '#ffffff', opacity: 1 }, size: 7, exponent: -0.28,
        propername: true, propernameType: 'name', propernameLimit: 1.5,
        designation: false, data: 'stars.6.json',
      },
      dsos: {
        show: libraryObjects, limit: 8, colors: true,
        names: true, namesType: 'desig', nameLimit: 6,
        size: null, exponent: 1.4, data: 'dsos.bright.json',
      },
      constellations: {
        show: true, names: true, namesType: 'desig',
        nameStyle: {
          fill: night ? '#e08a7a' : '#9aa7c9', align: 'center', baseline: 'middle', opacity: 0.9,
          font: ['13px DejaVu Sans, sans-serif', '12px DejaVu Sans, sans-serif', '11px DejaVu Sans, sans-serif'],
        },
        lines: true,
        lineStyle: { stroke: night ? '#c75f5f' : '#8aa0cc', width: 1.6, opacity: 0.85 },
        bounds: true,
        boundStyle: { stroke: night ? '#8f4343' : '#5a6e9e', width: 1.0, opacity: 0.7, dash: [4, 4] },
      },
      mw: { show: true, style: { fill: night ? '#c75f5f' : '#8aa0cc', opacity: night ? 0.07 : 0.10 } },
      lines: {
        graticule: {
          show: true, stroke: night ? '#5c2222' : '#26304a', width: 0.6, opacity: 0.9,
          lon: { pos: [], fill: night ? '#c96a6a' : '#6a7896', font: '10px DejaVu Sans, sans-serif' },
          lat: { pos: [], fill: night ? '#c96a6a' : '#6a7896', font: '10px DejaVu Sans, sans-serif' },
        },
        equatorial: { show: true, stroke: night ? '#5c2222' : '#26304a', width: 1.1, opacity: 0.55 },
        ecliptic: { show: true, stroke: night ? '#5c3a3a' : '#3c5a3c', width: 1.1, opacity: 0.55 },
        galactic: { show: false },
        supergalactic: { show: false },
      },
      planets: { show: false },
      horizon: { show: false },
      daylight: { show: false },
    };
  }

  // ─── Type filter helpers ──────────────────────────────────────────────
  function typeCategoryOf(type) {
    const t = (type || '').toUpperCase();
    for (const cat of TYPE_CATEGORIES) {
      if (cat.types.indexOf(t) !== -1) return cat.key;
    }
    return 'other';
  }
  function isTypeVisible(type) {
    return visibleCategories.has(typeCategoryOf(type));
  }

  // ─── Custom database-object overlay + mount marker ────────────────────
  function registerLayers() {
    Celestial.add({ type: 'raw', callback: function () {}, redraw: drawCustomLayers });
  }
  function toCoord(raHours, decDeg) {
    return [((raHours * 15) % 360 + 360) % 360, decDeg];
  }
  /**
   * Colour assigned by d3-celestial to the given symbol code.
   * Prefers the live library palette and falls back to its documented
   * defaults while the map library is not initialised yet.
   */
  function libraryColor(code) {
    if (typeof Celestial === 'undefined') return null;
    try {
      if (code === 'star') {
        if (typeof Celestial.starColor === 'function') {
          // Sun-like B-V gives the library's default warm-white star colour.
          const color = Celestial.starColor({ properties: { bv: 0.65 } });
          if (color) return color;
        }
        return null;
      }
      if (typeof Celestial.color === 'function') {
        const color = Celestial.color(code);
        if (color && color !== '#000') return color;
      }
    } catch (err) {
      // Fall through to the static library defaults below.
    }
    return null;
  }
  function typeColor(type) {
    const code = LIBRARY_TYPE_CODES[(type || '').toUpperCase()] || 'pos';
    if (isNightTheme()) return NIGHT_CODE_COLORS[code] || NIGHT_DEFAULT_COLOR;
    return libraryColor(code) ||
           LIBRARY_COLOR_FALLBACKS[code] ||
           DEFAULT_COLOR;
  }
  function typeLabel(type) {
    return TYPE_LABELS[(type || '').toUpperCase()] || (type || 'Object');
  }
  function markerShape(type) {
    return TYPE_SHAPES[(type || '').toUpperCase()] || DEFAULT_SHAPE;
  }

  /** Angular size of an object in arcminutes (major axis). */
  function angularSizeArcmin(o) {
    const a = Number(o.angular_size_arcmin);
    if (Number.isFinite(a) && a > 0) return a;
    const x = Number(o.apparent_dimensions_arcmin_x);
    if (Number.isFinite(x) && x > 0) {
      const y = Number(o.apparent_dimensions_arcmin_y);
      return Math.max(x, Number.isFinite(y) && y > 0 ? y : x);
    }
    return 0;
  }

  /**
   * Convert an object's angular size (arcmin) into an on-screen marker radius
   * by measuring the projected pixel distance of the same angular extent at the
   * object's position (works for both equirectangular and orthographic views).
   */
  function radiusForAngularSize(proj, coord, sizeArcmin) {
    const sizeDeg = Math.max(sizeArcmin, 0.5) / 60.0;
    const base = proj(coord);
    const shifted = proj([coord[0], Math.max(-89.9, Math.min(89.9, coord[1] + sizeDeg))]);
    if (!base || !shifted) return 0;
    const px = Math.hypot(shifted[0] - base[0], shifted[1] - base[1]);
    return Math.max(2.5, Math.min(60, px * 0.5));
  }

  /**
   * Draw a database-object marker on the raw canvas in the given shape.
   * Shapes follow common astronomical map symbols:
   *   dot        — stars, unknown
   *   circle     — variable stars, moons
   *   double     — double stars
   *   open-circle— open clusters (dashed)
   *   circle-cross— globular clusters
   *   circle-dot — planetary nebulae
   *   square     — diffuse/emission/reflection/dark nebulae
   *   ellipse    — galaxies
   *   diamond    — quasars, planets, dwarf planets, exoplanets
   *   ring       — supernova remnants
   *   cross      — asteroids, comets, artificial satellites, debris
   */
  function drawMarker(ctx, x, y, r, shape, color) {
    ctx.save();
    ctx.fillStyle = color;
    ctx.strokeStyle = color;
    ctx.lineWidth = Math.max(0.7, r * 0.18);

    switch (shape) {
      case 'circle': // open circle
        ctx.beginPath();
        ctx.arc(x, y, r, 0, 2 * Math.PI);
        ctx.stroke();
        break;

      case 'open-circle': // dashed circle
        ctx.setLineDash([r * 0.55, r * 0.4]);
        ctx.beginPath();
        ctx.arc(x, y, r, 0, 2 * Math.PI);
        ctx.stroke();
        ctx.setLineDash([]);
        break;

      case 'double': // two touching dots
        ctx.beginPath();
        ctx.arc(x - r * 0.55, y, r * 0.6, 0, 2 * Math.PI);
        ctx.arc(x + r * 0.55, y, r * 0.6, 0, 2 * Math.PI);
        ctx.fill();
        break;

      case 'circle-cross': // circle with a plus inside
        ctx.beginPath();
        ctx.arc(x, y, r, 0, 2 * Math.PI);
        ctx.stroke();
        ctx.beginPath();
        ctx.moveTo(x - r * 0.7, y); ctx.lineTo(x + r * 0.7, y);
        ctx.moveTo(x, y - r * 0.7); ctx.lineTo(x, y + r * 0.7);
        ctx.stroke();
        break;

      case 'circle-dot': // open circle with a filled centre
        ctx.beginPath();
        ctx.arc(x, y, r, 0, 2 * Math.PI);
        ctx.stroke();
        ctx.beginPath();
        ctx.arc(x, y, Math.max(0.9, r * 0.32), 0, 2 * Math.PI);
        ctx.fill();
        break;

      case 'square': // filled square
        ctx.beginPath();
        ctx.rect(x - r * 0.85, y - r * 0.85, r * 1.7, r * 1.7);
        ctx.fill();
        ctx.stroke();
        break;

      case 'diamond': // filled rotated square
        ctx.beginPath();
        ctx.moveTo(x, y - r * 1.2);
        ctx.lineTo(x + r * 1.2, y);
        ctx.lineTo(x, y + r * 1.2);
        ctx.lineTo(x - r * 1.2, y);
        ctx.closePath();
        ctx.fill();
        ctx.stroke();
        break;

      case 'ellipse': // filled elongated ellipse (galaxy)
        ctx.beginPath();
        ctx.ellipse(x, y, r * 1.5, r * 0.75, 0, 0, 2 * Math.PI);
        ctx.fill();
        ctx.stroke();
        break;

      case 'ring': // annulus
        ctx.beginPath();
        ctx.arc(x, y, r, 0, 2 * Math.PI);
        ctx.arc(x, y, r * 0.6, 0, 2 * Math.PI, true);
        ctx.fill('evenodd');
        break;

      case 'cross': // plus sign
        ctx.beginPath();
        ctx.moveTo(x - r, y); ctx.lineTo(x + r, y);
        ctx.moveTo(x, y - r); ctx.lineTo(x, y + r);
        ctx.stroke();
        break;

      case 'telescope': // telescope crosshair
        ctx.beginPath();
        ctx.arc(x, y, r * 0.85, 0, 2 * Math.PI);
        ctx.stroke();
        ctx.beginPath();
        ctx.moveTo(x - r * 1.35, y); ctx.lineTo(x + r * 1.35, y);
        ctx.moveTo(x, y - r * 1.35); ctx.lineTo(x, y + r * 1.35);
        ctx.stroke();
        break;

      case 'dot':
      default: // filled dot
        ctx.beginPath();
        ctx.arc(x, y, r, 0, 2 * Math.PI);
        ctx.fill();
        break;
    }
    ctx.restore();
  }

  /** Zoom-dependent magnitude limit for showing short-name labels. */
  function labelMagLimit(z) {
    if (z <= 1) return 2;
    return Math.min(10, 2 + (z - 1) * 2.0);
  }

  /** Normalise a compact catalog designation ("M31", "NGC 224", "IC 434", "C14"). */
  function normalizeCatalogDesignation(s) {
    if (!s) return '';
    const t = String(s).trim();
    let m = t.match(/^(M|Messier)\s*[- #]?\s*(\d{1,6})$/i);
    if (m) return 'M' + m[2];
    m = t.match(/^(NGC|IC)\s*[- #]?\s*(\d{1,6})$/i);
    if (m) return m[1].toUpperCase() + ' ' + m[2];
    m = t.match(/^(C|Caldwell)\s*[- #]?\s*(\d{1,6})$/i);
    if (m) return 'C' + m[2];
    return '';
  }

  /** Derive a compact, human-friendly label for an object. */
  function shortObjectName(o) {
    const name = String(o.name || '').trim();
    const alt = String(o.alternate_names || '').trim();
    const catalogId = String(o.catalog_id || '').trim();

    // 1. Compact catalog designation (M/NGC/IC/Caldwell).
    for (const c of [catalogId, name]) {
      const d = normalizeCatalogDesignation(c);
      if (d) return d;
    }

    // 2. Single-word common name (Sirius, Vega, Polaris, ...).
    if (name && name.length <= 14 && !/\s/.test(name) && /^[A-Za-z]/.test(name) && !/\d/.test(name)) {
      return name;
    }

    // 3. First short alternate-name token (e.g. Bayer "α CMa", "61 Cyg").
    const tokens = alt.split(',').map((s) => s.trim()).filter((s) => s && s.length <= 16);
    if (tokens.length) return tokens[0];

    // 4. Fall back to a truncated primary name.
    return name.length > 14 ? name.slice(0, 14) : (name || 'Object');
  }

  function drawObjectLabel(ctx, x, y, r, text) {
    if (!text) return;
    ctx.save();
    ctx.font = '10px DejaVu Sans, sans-serif';
    ctx.textBaseline = 'middle';
    ctx.textAlign = 'left';
    const ox = x + r + 3;
    ctx.lineJoin = 'round';
    ctx.lineWidth = 3;
    ctx.strokeStyle = isNightTheme() ? 'rgba(20,4,4,0.85)' : 'rgba(10,12,24,0.85)';
    ctx.strokeText(text, ox, y);
    ctx.fillStyle = isNightTheme() ? '#ffb3a3' : '#e6edfa';
    ctx.fillText(text, ox, y);
    ctx.restore();
  }
  function dsoTypeLabel(code) {
    return DSO_TYPE_LABELS[code] || (code || 'Deep-Sky Object');
  }
  function currentZoom() {
    if (typeof Celestial !== 'undefined' && typeof Celestial.zoomBy === 'function') {
      const z = Celestial.zoomBy();
      if (Number.isFinite(z) && z > 0) return z;
    }
    return 1;
  }
  function magnitudeForZoom(z) {
    // At zoom 1 only the brightest objects are shown.  Every further zoom step
    // progressively reveals fainter objects in the viewed region — existing
    // (brighter) objects never disappear.
    if (z <= 1) return 4;
    return Math.min(MAX_MAG, 4 + (z - 1) * 4.0);
  }

  // d3-celestial sizing laws (celestial.min.js defaults):
  //   star point radius = stars.size * Kt * exp(stars.exponent * (mag + 2))
  //   DSO symbol size   = 4 * Kt * exp(-0.05 * (mag + 2)), radius = sqrt(size)/2
  // Kt equals sqrt(current zoom) for the adaptable projection, i.e. `adapt`.
  const STAR_SIZE = 7;
  const STAR_EXPONENT = -0.28;
  const DSO_SIZE = 4;
  const DSO_EXPONENT = -0.05;

  /**
   * Marker radius for point-like database objects, mirroring the size curve
   * d3-celestial uses for its own star and deep-sky layers. Bright objects are
   * therefore slightly smaller than before, while the zoom response matches
   * the library-sourced view.
   */
  function pointRadiusForMagnitude(type, mag, adapt) {
    if (STAR_LIKE_TYPES.has(type)) {
      const radius = STAR_SIZE * adapt * Math.exp(STAR_EXPONENT * (mag + 2));
      return Math.max(1.0, Math.min(7, radius));
    }
    const symbolSize = DSO_SIZE * adapt * Math.exp(DSO_EXPONENT * (mag + 2));
    return Math.max(1.2, Math.min(6, Math.sqrt(symbolSize) / 2));
  }

  // d3-celestial paints a fixed 15°×10° graticule. Extra, progressively denser
  // grid lines are added on the raw overlay so zooming in reveals a finer grid
  // (5° → 2° → 1°) without touching the library configuration.
  const GRATICULE_LEVELS = [
    { minZoom: 6.0, step: 1, alpha: 0.16 },
    { minZoom: 2.5, step: 2, alpha: 0.22 },
    { minZoom: 1.4, step: 5, alpha: 0.28 },
  ];
  function graticuleLevelForZoom(zoom) {
    for (const level of GRATICULE_LEVELS) {
      if (zoom >= level.minZoom) return level;
    }
    return null;
  }
  function drawAdaptiveGraticule(ctx, proj, clip, zoom) {
    const level = graticuleLevelForZoom(zoom);
    if (!level) return;
    const step = level.step;
    // Coarser point sampling keeps the number of projections low while still
    // following the projection curvature closely enough at these spacings.
    const sampleStep = Math.max(step, 5);
    ctx.save();
    ctx.strokeStyle = isNightTheme()
      ? `rgba(120, 34, 34, ${level.alpha})`
      : `rgba(38, 48, 74, ${level.alpha})`;
    ctx.lineWidth = 0.5;
    ctx.beginPath();

    // Meridians (constant RA), sampled in declination.
    for (let lon = 0; lon < 360; lon += step) {
      let drawing = false;
      for (let dec = -90; dec <= 90; dec += sampleStep) {
        const coord = [lon, dec];
        if (!clip(coord)) { drawing = false; continue; }
        const pt = proj(coord);
        if (!pt || !Number.isFinite(pt[0]) || !Number.isFinite(pt[1])) {
          drawing = false;
          continue;
        }
        if (drawing) ctx.lineTo(pt[0], pt[1]);
        else { ctx.moveTo(pt[0], pt[1]); drawing = true; }
      }
    }

    // Parallels (constant Dec), sampled in right ascension.
    for (let dec = -90 + step; dec < 90; dec += step) {
      let drawing = false;
      for (let lon = 0; lon <= 360; lon += sampleStep) {
        const coord = [lon, dec];
        if (!clip(coord)) { drawing = false; continue; }
        const pt = proj(coord);
        if (!pt || !Number.isFinite(pt[0]) || !Number.isFinite(pt[1])) {
          drawing = false;
          continue;
        }
        if (drawing) ctx.lineTo(pt[0], pt[1]);
        else { ctx.moveTo(pt[0], pt[1]); drawing = true; }
      }
    }

    ctx.stroke();
    ctx.restore();
  }

  function drawCustomLayers() {
    if (typeof Celestial === 'undefined' || !Celestial.context || !Celestial.map) return;
    const ctx = Celestial.context;
    const proj = Celestial.map.projection();
    const clip = (typeof Celestial.clip === 'function') ? Celestial.clip : function () { return 1; };
    const zoom = currentZoom();
    const magLimit = magnitudeForZoom(zoom);
    const adapt = Math.sqrt(Math.max(1, zoom));

    // Background grid first, so markers and labels stay on top.
    drawAdaptiveGraticule(ctx, proj, clip, zoom);

    if (source === 'database') {
      const labels = [];
      const labelMag = labelMagLimit(zoom);
      for (const o of displayObjects) {
        if (!isTypeVisible(o.object_type)) continue;
        const ra = Number(o.ra_hours);
        const dec = Number(o.dec_degrees);
        if (!Number.isFinite(ra) || !Number.isFinite(dec)) continue;

        const mag = Number(o.v_magnitude);
        const hasMag = Number.isFinite(mag) && mag !== 0;
        if (hasMag && mag > magLimit) continue;

        const coord = toCoord(ra, dec);
        if (!clip(coord)) continue;
        const pt = proj(coord);
        if (!pt) continue;

        const type = (o.object_type || '').toUpperCase();
        const isExtended = EXTENDED_TYPES.has(type);
        const extSizeArcmin = isExtended ? angularSizeArcmin(o) : 0;

        // Extended objects (galaxies, nebulae, clusters, remnants) are sized by
        // their apparent angular size; point-like objects by magnitude.
        let r;
        if (extSizeArcmin > 0) {
          r = radiusForAngularSize(proj, coord, extSizeArcmin);
        } else {
          r = hasMag
            ? pointRadiusForMagnitude(type, mag, adapt)
            : 2.5;
        }

        // Bright point-like objects keep their type-specific symbol; fainter
        // objects collapse to a simple dot.  The threshold follows magnitude
        // (not the new, smaller radii) so symbol usage stays as before.
        // Extended objects always keep their symbol because their size encodes
        // the angular extent.
        const shape = isExtended
          ? markerShape(o.object_type)
          : ((hasMag && mag > 4.0) ? 'dot' : markerShape(o.object_type));

        drawMarker(ctx, pt[0], pt[1], r, shape, typeColor(o.object_type));

        // Collect labels for the brightest objects.  The threshold follows the
        // zoom, so zooming in progressively reveals fainter names while the
        // already-visible bright names stay.
        if (hasMag && mag <= labelMag) {
          labels.push({ x: pt[0], y: pt[1], r: r, text: shortObjectName(o), mag: mag });
        }
      }

      // Prefer the brightest objects when capping the label count — otherwise a
      // large database fills the budget with arbitrary (e.g. alphabetically
      // first) faint objects and the bright names disappear while zooming.
      labels.sort((a, b) => a.mag - b.mag);
      const cappedLabels = labels.slice(0, 400);
      // Draw faintest first so the brightest labels are rendered on top.
      for (let i = cappedLabels.length - 1; i >= 0; i--) {
        const lb = cappedLabels[i];
        drawObjectLabel(ctx, lb.x, lb.y, lb.r, lb.text);
      }
    }

    // Telescope position marker — shown whenever the on-sky position is known.
    // current_ra/current_dec is valid for a homed mount even before
    // TPOINT/bootstrap calibration (especially EQUATORIAL), so gate on the
    // position being finite/non-degenerate rather than on calibration state.
    if (hasMountPosition()) {
      const coord = toCoord(mountRaHours, mountDecDeg);
      if (clip(coord)) {
        const pt = proj(coord);
        if (pt) {
          ctx.strokeStyle = isNightTheme() ? NIGHT_TELESCOPE_COLOR : '#ffd54f';
          ctx.lineWidth = 1.6;
          ctx.beginPath();
          ctx.arc(pt[0], pt[1], 9, 0, 2 * Math.PI);
          ctx.stroke();
          ctx.beginPath();
          ctx.moveTo(pt[0] - 13, pt[1]); ctx.lineTo(pt[0] + 13, pt[1]);
          ctx.moveTo(pt[0], pt[1] - 13); ctx.lineTo(pt[0], pt[1] + 13);
          ctx.stroke();
        }
      }
    }
  }

  function redrawMap() {
    if (mapCreated && typeof Celestial !== 'undefined' && typeof Celestial.redraw === 'function') {
      Celestial.redraw();
    }
  }

  // ─── Hit-testing ──────────────────────────────────────────────────────
  function containerPoint(ev) {
    const rect = containerEl.getBoundingClientRect();
    return { x: ev.clientX - rect.left, y: ev.clientY - rect.top };
  }
  function findObjectAt(ev) {
    if (!mapCreated || typeof Celestial === 'undefined' || !Celestial.map) return null;
    const proj = Celestial.map.projection();
    const clip = (typeof Celestial.clip === 'function') ? Celestial.clip : function () { return 1; };
    const sp = containerPoint(ev);

    let best = null;
    let bestDist = 12 * 12;

    if (source === 'database') {
      for (const o of displayObjects) {
        if (!isTypeVisible(o.object_type)) continue;
        const ra = Number(o.ra_hours);
        const dec = Number(o.dec_degrees);
        if (!Number.isFinite(ra) || !Number.isFinite(dec)) continue;
        const coord = toCoord(ra, dec);
        if (!clip(coord)) continue;
        const pt = proj(coord);
        if (!pt) continue;
        const dx = pt[0] - sp.x;
        const dy = pt[1] - sp.y;
        const dist = dx * dx + dy * dy;
        if (dist < bestDist) { bestDist = dist; best = { kind: 'db', o: o }; }
      }
    } else if (Celestial.container) {
      Celestial.container.selectAll('.star').each(function (d) {
        const coord = d.geometry.coordinates;
        if (!clip(coord)) return;
        const pt = proj(coord);
        if (!pt) return;
        const dx = pt[0] - sp.x;
        const dy = pt[1] - sp.y;
        const dist = dx * dx + dy * dy;
        if (dist < bestDist) { bestDist = dist; best = { kind: 'star', d: d }; }
      });
      Celestial.container.selectAll('.dso').each(function (d) {
        const coord = d.geometry.coordinates;
        if (!clip(coord)) return;
        const pt = proj(coord);
        if (!pt) return;
        const dx = pt[0] - sp.x;
        const dy = pt[1] - sp.y;
        const dist = dx * dx + dy * dy;
        if (dist < bestDist) { bestDist = dist; best = { kind: 'dso', d: d }; }
      });
    }
    return best;
  }

  // ─── Popup ────────────────────────────────────────────────────────────
  function t(key, fallback) {
    if (typeof I18n !== 'undefined' && typeof I18n.t === 'function') {
      try { return I18n.t(key); } catch (e) { /* fall through */ }
    }
    return fallback;
  }
  function formatRa(ra) {
    if (!Number.isFinite(ra)) return '—';
    if (typeof Utils !== 'undefined' && typeof Utils.formatRA === 'function') return Utils.formatRA(ra);
    return Number(ra).toFixed(2) + 'h';
  }
  function formatDec(dec) {
    if (!Number.isFinite(dec)) return '—';
    if (typeof Utils !== 'undefined' && typeof Utils.formatDec === 'function') return Utils.formatDec(dec);
    return Number(dec).toFixed(2) + '°';
  }
  function starDisplayName(id) {
    const s = starNames[String(id)];
    if (!s) return 'HIP ' + id;
    const c = s.c || '';
    if (s.name) return s.name;
    if (s.bayer) return c ? `${s.bayer} ${c}` : s.bayer;
    if (s.flam) return c ? `${s.flam} ${c}` : s.flam;
    if (s.hip) return s.hip;
    if (s.desig) return c ? `${s.desig} ${c}` : s.desig;
    return 'HIP ' + id;
  }
  function starAllNames(id) {
    const names = [];
    const s = starNames[String(id)];
    const c = s ? (s.c || '') : '';
    if (s) {
      if (s.name) names.push(s.name);
      if (s.bayer) names.push(c ? `${s.bayer} ${c}` : s.bayer);
      if (s.flam) names.push(c ? `${s.flam} ${c}` : s.flam);
      if (s.hip) names.push(s.hip);
      if (s.hd) names.push(s.hd);
      if (s.var) names.push(c ? `${s.var} ${c}` : s.var);
      if (s.desig) names.push(c ? `${s.desig} ${c}` : s.desig);
    }
    const hip = 'HIP ' + id;
    if (names.indexOf(hip) === -1) names.push(hip);
    return names;
  }
  function objectLabel(o) {
    return o.name || o.catalog_name || o.id || 'Object';
  }
  function addInfoRow(dl, label, value) {
    const dt = document.createElement('dt');
    dt.textContent = label;
    const dd = document.createElement('dd');
    dd.textContent = value;
    dl.append(dt, dd);
  }

  function buildDetails(hit) {
    if (hit.kind === 'db') {
      const o = hit.o;
      const ra = Number(o.ra_hours);
      const dec = Number(o.dec_degrees);
      const mag = Number(o.v_magnitude);
      const names = [];
      if (o.name) names.push(o.name);
      if (o.alternate_names) {
        String(o.alternate_names).split(',').forEach((n) => {
          const nm = n.trim();
          if (nm && names.indexOf(nm) === -1) names.push(nm);
        });
      }
      return {
        title: objectLabel(o),
        raHours: ra,
        decDegrees: dec,
        names: names,
        rows: [
          [t('skymap.popup_type', 'Type'), typeLabel(o.object_type)],
          [t('skymap.popup_magnitude', 'Magnitude'), (Number.isFinite(mag) && mag !== 0) ? mag.toFixed(2) : '—'],
          [t('skymap.popup_ra', 'RA'), formatRa(ra)],
          [t('skymap.popup_dec', 'Dec'), formatDec(dec)],
          [t('skymap.popup_catalog', 'Catalog'), o.catalog_name || '—'],
        ],
      };
    }

    const d = hit.d;
    const coord = d.geometry.coordinates;
    const raHours = coord[0] / 15.0;
    const decDeg = coord[1];

    if (hit.kind === 'star') {
      const mag = Number(d.properties.mag);
      return {
        title: starDisplayName(d.id),
        raHours: raHours,
        decDegrees: decDeg,
        names: starAllNames(d.id),
        rows: [
          [t('skymap.popup_type', 'Type'), 'Star'],
          [t('skymap.popup_magnitude', 'Magnitude'), Number.isFinite(mag) ? mag.toFixed(2) : '—'],
          [t('skymap.popup_ra', 'RA'), formatRa(raHours)],
          [t('skymap.popup_dec', 'Dec'), formatDec(decDeg)],
        ],
      };
    }

    const mag = Number(d.properties.mag);
    const dsoNames = [];
    if (d.properties.desig) dsoNames.push(d.properties.desig);
    if (d.id && dsoNames.indexOf(d.id) === -1) dsoNames.push(d.id);
    return {
      title: d.properties.desig || d.id || 'Deep-Sky Object',
      raHours: raHours,
      decDegrees: decDeg,
      names: dsoNames,
      rows: [
        [t('skymap.popup_type', 'Type'), dsoTypeLabel(d.properties.type)],
        [t('skymap.popup_magnitude', 'Magnitude'), Number.isFinite(mag) ? mag.toFixed(2) : '—'],
        [t('skymap.popup_ra', 'RA'), formatRa(raHours)],
        [t('skymap.popup_dec', 'Dec'), formatDec(decDeg)],
      ],
    };
  }

  function showPopup(details) {
    if (!popupEl) return;
    selectedObject = { name: details.title, raHours: details.raHours, decDegrees: details.decDegrees };
    const titleEl = document.getElementById('skymap-popup-title');
    const bodyEl = document.getElementById('skymap-popup-body');
    if (titleEl) titleEl.textContent = details.title;
    if (bodyEl) {
      bodyEl.textContent = '';
      if (Array.isArray(details.names) && details.names.length) {
        addInfoRow(bodyEl, t('skymap.popup_names', 'Names'), details.names.join(', '));
      }
      for (const [label, value] of details.rows) addInfoRow(bodyEl, label, value);
    }
    const slewBtn = document.getElementById('skymap-popup-slew');
    const trackBtn = document.getElementById('skymap-popup-track');
    if (slewBtn) slewBtn.textContent = t('db.slew_btn', 'Slew');
    if (trackBtn) trackBtn.textContent = t('slew.track_btn', 'Slew & Track');
    popupEl.hidden = false;
  }
  function hidePopup() {
    if (popupEl) popupEl.hidden = true;
    selectedObject = null;
  }
  async function runAction(action) {
    const sel = selectedObject;
    if (!sel) return;
    const ra = sel.raHours;
    const dec = sel.decDegrees;
    if (!Number.isFinite(ra) || !Number.isFinite(dec)) {
      App.showToast('Object has no coordinates', 'error');
      hidePopup();
      return;
    }
    const name = sel.name;
    hidePopup();
    try {
      // Map markers come from J2000 catalogues; the controller slews/tracks in
      // the apparent (of-date) frame. Precess J2000 → JNow so the web map
      // matches the INDI/ASCOM Goto behaviour.
      const target = j2000ToJNow(ra, dec);
      if (action === 'track') {
        await Api.trackObject(target.ra, target.dec);
        App.showToast(`${t('slew.track_btn', 'Slew & Track')} — ${name}`, 'success');
      } else {
        await Api.slewToCoordinates(target.ra, target.dec);
        App.showToast(`Slew — ${name}`, 'info');
      }
    } catch (err) {
      App.showToast(`${action === 'track' ? 'Track' : 'Slew'} failed: ${err.message}`, 'error');
    }
  }

  // ─── Mode & source switching ──────────────────────────────────────────
  function updateModeButtons() {
    const eq = document.getElementById('skymap-mode-eq');
    const polar = document.getElementById('skymap-mode-polar');
    const obs = document.getElementById('skymap-mode-obs');
    if (eq) eq.classList.toggle('active', viewMode === 'equatorial');
    if (polar) polar.classList.toggle('active', viewMode === 'polar');
    if (obs) obs.classList.toggle('active', viewMode === 'horizontal');
  }
  function updateSourceControl() {
    if (sourceEl) sourceEl.value = source;
  }
  async function setViewMode(mode) {
    if (viewMode === mode) return;
    viewMode = mode;
    updateModeButtons();
    hidePopup();
    if (mode === 'horizontal') await loadMountState();
    if (mapCreated) {
      Celestial.rotate({ center: centerForMode() });
      Celestial.reproject({ projection: projectionForMode() });
    }
    applyFullscreenLayout();
  }
  async function setSource(src) {
    if (source === src) return;
    source = src;
    updateSourceControl();
    hidePopup();
    if (mapCreated) {
      Celestial.apply({ stars: { show: src === 'library' }, dsos: { show: src === 'library' } });
    }
    if (src === 'database' && objects.length === 0) await loadObjects();
    redrawMap();
  }

  // ─── Types menu ───────────────────────────────────────────────────────
  function buildTypesMenu() {
    if (!typesMenuEl) return;
    typesMenuEl.textContent = '';
    TYPE_CATEGORIES.forEach((cat) => {
      const label = document.createElement('label');
      label.className = 'skymap-types-item';
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.checked = visibleCategories.has(cat.key);
      cb.dataset.category = cat.key;
      const span = document.createElement('span');
      span.textContent = cat.label;
      label.append(cb, span);
      typesMenuEl.appendChild(label);
    });
  }
  function toggleTypesMenu() {
    if (!typesMenuEl) return;
    typesMenuEl.hidden = !typesMenuEl.hidden;
  }
  function onTypesChange(cb) {
    if (cb.checked) visibleCategories.add(cb.dataset.category);
    else visibleCategories.delete(cb.dataset.category);
    redrawMap();
  }

  // ─── Search ───────────────────────────────────────────────────────────
  function searchLibraryObject(q) {
    if (typeof Celestial === 'undefined' || !Celestial.container) return null;
    let found = null;
    Celestial.container.selectAll('.star').each(function (d) {
      if (found) return;
      const name = starDisplayName(d.id).toLowerCase();
      if (name.indexOf(q) !== -1 || String(d.id) === q) {
        found = { kind: 'star', d: d };
      }
    });
    if (!found) {
      Celestial.container.selectAll('.dso').each(function (d) {
        if (found) return;
        const desig = (d.properties.desig || d.id || '').toLowerCase();
        if (desig.indexOf(q) !== -1) found = { kind: 'dso', d: d };
      });
    }
    return found;
  }

  async function handleSearch() {
    const q = (searchInputEl ? searchInputEl.value : '').trim();
    if (!q) return;
    let hit = null;
    if (source === 'database') {
      try {
        const res = await Api.searchObjects({ query: q, limit: 5 });
        const objs = (res && res.objects) || [];
        if (objs.length) hit = { kind: 'db', o: objs[0] };
      } catch (err) {
        console.warn('[SkyMap] Search failed:', err);
      }
    } else {
      hit = searchLibraryObject(q.toLowerCase());
    }
    if (!hit) {
      App.showToast(t('skymap.no_result', 'Object not found'), 'warning');
      return;
    }
    const details = buildDetails(hit);
    if (mapCreated && Number.isFinite(details.raHours) && Number.isFinite(details.decDegrees)) {
      Celestial.rotate({ center: [((details.raHours * 15) % 360 + 360) % 360, details.decDegrees, 0] });
    }
    showPopup(details);
  }

  // ─── Maximise / centre on mount ───────────────────────────────────────
  function toggleMaximize() {
    if (!panelEl) return;
    if (document.fullscreenElement) {
      if (document.exitFullscreen) document.exitFullscreen();
    } else if (panelEl.requestFullscreen) {
      panelEl.requestFullscreen();
    }
  }

  function applyFullscreenLayout() {
    if (!panelEl || !containerEl) return;
    const fs = document.fullscreenElement === panelEl;
    if (!fs || viewMode === 'equatorial') {
      containerEl.style.maxWidth = '';
      return;
    }
    // Square projections (orthographic: polar / observer) must fit the
    // available height, otherwise the map gets clipped to half its size.
    const stage = containerEl.parentElement;
    const rect = stage ? stage.getBoundingClientRect() : null;
    const h = rect ? rect.height : 0;
    containerEl.style.maxWidth = (h > 0 ? Math.floor(h) : Math.min(window.innerWidth, window.innerHeight)) + 'px';
  }

  async function refreshMap() {
    await loadMountState();
    if (source === 'database') await loadObjects();
    redrawMap();
  }
  function hasMountPosition() {
    return Number.isFinite(mountRaHours) && Number.isFinite(mountDecDeg) &&
           !(mountRaHours === 0 && mountDecDeg === 0);
  }
  function centerOnMount() {
    if (!hasMountPosition() || !mapCreated || typeof Celestial === 'undefined') return;
    // Center the current view on the telescope's on-sky position WITHOUT
    // changing the projection type (equirectangular RA/Dec, polar or observer
    // orthographic all keep their projection — only the rotation center moves).
    Celestial.rotate({ center: [((mountRaHours * 15) % 360 + 360) % 360, mountDecDeg, 0] });
    redrawMap();
  }
  function updateCenterButton() {
    if (centerMountBtnEl) centerMountBtnEl.disabled = !hasMountPosition();
  }

  // ─── Zoom & legend ────────────────────────────────────────────────────
  function zoomIn() {
    if (!mapCreated || typeof Celestial === 'undefined') return;
    Celestial.zoomBy(1.25);
    redrawMap();
  }
  function zoomOut() {
    if (!mapCreated || typeof Celestial === 'undefined') return;
    Celestial.zoomBy(0.8);
    redrawMap();
  }
  function zoomReset() {
    if (!mapCreated || typeof Celestial === 'undefined') return;
    const z = currentZoom();
    if (Number.isFinite(z) && z > 0) Celestial.zoomBy(1 / z);
    redrawMap();
  }

  function categoryColor(cat) {
    for (const ty of cat.types) {
      if (Object.prototype.hasOwnProperty.call(LIBRARY_TYPE_CODES, ty)) {
        return typeColor(ty);
      }
    }
    return typeColor('UNKNOWN_TYPE');
  }

  /**
   * Render the symbol(s) of a legend entry onto a small canvas, reusing the
   * same drawMarker() used on the map so the legend exactly matches the map.
   */
  function createLegendIcon(shapes, color) {
    const slot = 14;
    const canvas = document.createElement('canvas');
    canvas.className = 'skymap-legend-icon';
    canvas.width = Math.max(slot, shapes.length * slot);
    canvas.height = 16;
    const ctx = canvas.getContext('2d');
    const cy = 8;
    shapes.forEach((shape, i) => {
      drawMarker(ctx, slot / 2 + i * slot, cy, 4.0, shape, color);
    });
    return canvas;
  }

  function renderLegend() {
    if (!legendEl) return;
    legendEl.textContent = '';

    const title = document.createElement('span');
    title.className = 'skymap-legend-title';
    title.textContent = t('skymap.legend_title', 'Legend:');
    legendEl.appendChild(title);

    TYPE_CATEGORIES.forEach((cat) => {
      const item = document.createElement('span');
      item.className = 'skymap-legend-item';
      item.appendChild(createLegendIcon(CATEGORY_SHAPES[cat.key] || ['dot'], categoryColor(cat)));
      const label = document.createElement('span');
      label.textContent = cat.label;
      item.append(label);
      legendEl.appendChild(item);
    });

    const mountItem = document.createElement('span');
    mountItem.className = 'skymap-legend-item';
    mountItem.appendChild(createLegendIcon(['telescope'], isNightTheme() ? NIGHT_TELESCOPE_COLOR : '#ffd54f'));
    const mountLabel = document.createElement('span');
    mountLabel.textContent = t('skymap.legend_telescope', 'Telescope');
    mountItem.append(mountLabel);
    legendEl.appendChild(mountItem);
  }

  // ─── Events ───────────────────────────────────────────────────────────
  function onClick(ev) {
    const moved = pointerDownPos
      ? Math.hypot(ev.clientX - pointerDownPos.x, ev.clientY - pointerDownPos.y)
      : 0;
    if (moved > 6) return;
    const hit = findObjectAt(ev);
    if (hit) showPopup(buildDetails(hit));
    else hidePopup();
  }

  function bindEvents() {
    if (!containerEl) return;

    containerEl.addEventListener('pointerdown', (ev) => {
      pointerDownPos = { x: ev.clientX, y: ev.clientY };
    });
    containerEl.addEventListener('click', onClick);

    // Re-render the custom overlay after mouse-wheel zooming so the magnitude
    // filter picks up the new zoom level.  d3-celestial may not run our
    // raw-layer callback on wheel events, which previously left the visible
    // object set unchanged while zooming.
    let wheelFrame = null;
    containerEl.addEventListener('wheel', () => {
      if (wheelFrame) return;
      wheelFrame = requestAnimationFrame(() => {
        wheelFrame = null;
        redrawMap();
      });
    }, { passive: true });

    if (popupEl) {
      popupEl.addEventListener('click', (ev) => {
        if (ev.target === popupEl) hidePopup();
      });
      const closeBtn = document.getElementById('skymap-popup-close');
      if (closeBtn) closeBtn.addEventListener('click', hidePopup);
      const slewBtn = document.getElementById('skymap-popup-slew');
      const trackBtn = document.getElementById('skymap-popup-track');
      if (slewBtn) slewBtn.addEventListener('click', () => runAction('slew'));
      if (trackBtn) trackBtn.addEventListener('click', () => runAction('track'));
    }

    if (sourceEl) sourceEl.addEventListener('change', () => setSource(sourceEl.value));

    if (searchBtnEl) searchBtnEl.addEventListener('click', handleSearch);
    if (searchInputEl) searchInputEl.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') handleSearch(); });

    if (typesToggleEl) typesToggleEl.addEventListener('click', toggleTypesMenu);
    if (typesMenuEl) {
      typesMenuEl.addEventListener('change', (ev) => {
        if (ev.target && ev.target.dataset && ev.target.dataset.category) onTypesChange(ev.target);
      });
    }
    document.addEventListener('click', (ev) => {
      if (typesMenuEl && !typesMenuEl.hidden && typesToggleEl &&
          !typesMenuEl.contains(ev.target) && !typesToggleEl.contains(ev.target)) {
        typesMenuEl.hidden = true;
      }
    });

    if (centerMountBtnEl) centerMountBtnEl.addEventListener('click', centerOnMount);
    if (maximizeBtnEl) maximizeBtnEl.addEventListener('click', toggleMaximize);
    if (refreshBtnEl) refreshBtnEl.addEventListener('click', refreshMap);
    if (zoomInBtnEl) zoomInBtnEl.addEventListener('click', zoomIn);
    if (zoomOutBtnEl) zoomOutBtnEl.addEventListener('click', zoomOut);
    if (zoomResetBtnEl) zoomResetBtnEl.addEventListener('click', zoomReset);
    document.addEventListener('fullscreenchange', () => {
      if (maximizeBtnEl) maximizeBtnEl.classList.toggle('active', !!document.fullscreenElement);
      applyFullscreenLayout();
      // Recompute the d3-celestial canvas once the fullscreen layout settles.
      if (mapCreated && typeof Celestial !== 'undefined' && typeof Celestial.resize === 'function') {
        setTimeout(() => { applyFullscreenLayout(); Celestial.resize(); }, 50);
      }
    });

    const eqBtn = document.getElementById('skymap-mode-eq');
    const polarBtn = document.getElementById('skymap-mode-polar');
    const obsBtn = document.getElementById('skymap-mode-obs');
    if (eqBtn) eqBtn.addEventListener('click', () => setViewMode('equatorial'));
    if (polarBtn) polarBtn.addEventListener('click', () => setViewMode('polar'));
    if (obsBtn) obsBtn.addEventListener('click', () => setViewMode('horizontal'));
  }

  // ─── Lazy map creation ────────────────────────────────────────────────
  function ensureMap() {
    if (mapCreated || !containerEl) return;
    if (containerEl.clientWidth < 10) return;
    if (typeof Celestial === 'undefined' || typeof Celestial.display !== 'function') {
      console.warn('[SkyMap] d3-celestial library is not available');
      return;
    }

    registerLayers();
    Celestial.display(buildConfig());
    mapCreated = true;

    loadStarNames();
    startMountPolling();
    if (source === 'database') loadObjects();
  }

  function bindVisibilityObserver() {
    const panel = document.getElementById('panel-skymap');
    if (!panel || !('MutationObserver' in window)) {
      ensureMap();
      return;
    }
    const observer = new MutationObserver(() => {
      if (panel.classList.contains('active')) setTimeout(ensureMap, 50);
    });
    observer.observe(panel, { attributes: true, attributeFilter: ['class'] });
    ensureMap();
  }

  // Re-apply the red/night-vision palette when the theme toggle flips the
  // `red-theme` class on <body>. The base map configuration (background,
  // constellation lines, graticule, Milky Way) and the custom overlay are all
  // painted from hard-coded colours, so they must be re-applied explicitly.
  let lastNightTheme = null;
  function applyTheme() {
    if (!mapCreated || typeof Celestial === 'undefined' || typeof Celestial.apply !== 'function') return;
    const zoom = currentZoom();
    Celestial.apply(buildConfig());
    if (Number.isFinite(zoom) && zoom > 1) {
      try { Celestial.zoomBy(zoom); } catch (err) { /* keep the applied defaults */ }
    }
    redrawMap();
    renderLegend();
  }

  function bindThemeObserver() {
    if (!('MutationObserver' in window) || !document.body) return;
    const check = () => {
      const night = isNightTheme();
      if (night !== lastNightTheme) {
        lastNightTheme = night;
        applyTheme();
      }
    };
    const observer = new MutationObserver(check);
    observer.observe(document.body, { attributes: true, attributeFilter: ['class'] });
    check();
  }

  // ─── Public API ───────────────────────────────────────────────────────
  function init() {
    if (initialized) return;
    initialized = true;
    containerEl = document.getElementById(CONTAINER_ID);
    if (!containerEl) return;
    panelEl = document.getElementById('skymap-panel');
    refreshBtnEl = document.getElementById('skymap-refresh');
    popupEl = document.getElementById('skymap-popup');
    sourceEl = document.getElementById('skymap-source');
    searchInputEl = document.getElementById('skymap-search-input');
    searchBtnEl = document.getElementById('skymap-search-btn');
    typesToggleEl = document.getElementById('skymap-types-toggle');
    typesMenuEl = document.getElementById('skymap-types-menu');
    centerMountBtnEl = document.getElementById('skymap-center-mount');
    maximizeBtnEl = document.getElementById('skymap-maximize');
    zoomInBtnEl = document.getElementById('skymap-zoom-in');
    zoomOutBtnEl = document.getElementById('skymap-zoom-out');
    zoomResetBtnEl = document.getElementById('skymap-zoom-reset');
    legendEl = document.getElementById('skymap-legend');
    if (searchInputEl) searchInputEl.placeholder = t('skymap.search_placeholder', 'Search object...');

    buildTypesMenu();
    updateModeButtons();
    updateSourceControl();
    updateCenterButton();
    renderLegend();
    bindEvents();
    bindVisibilityObserver();
    bindThemeObserver();
  }

  return { init };
})();
