#!/usr/bin/env node
/* Temporary i18n consistency checker (PL/EN dictionaries + static HTML + JS usages). */
'use strict';
const fs = require('fs');
const path = require('path');

const root = path.resolve(__dirname, '..');
const i18nPath = path.join(root, 'web/public/js/i18n.js');
const htmlPath = path.join(root, 'web/public/index.html');

const i18nSrc = fs.readFileSync(i18nPath, 'utf8');

function extractDict(src, lang) {
  const startMarker = `    ${lang}: {`;
  const start = src.indexOf(startMarker);
  if (start < 0) return new Set();
  // Find the matching closing "    }" that ends the language object.
  // Dictionaries are followed by either another lang or "  };".
  let end;
  if (lang === 'en') {
    end = src.indexOf('    pl: {', start);
  } else {
    end = src.indexOf('\n  };', start);
  }
  const region = src.slice(start, end);
  const keys = new Set();
  const re = /^\s+'([^']+)':/gm;
  let m;
  while ((m = re.exec(region)) !== null) keys.add(m[1]);
  return keys;
}

const en = extractDict(i18nSrc, 'en');
const pl = extractDict(i18nSrc, 'pl');

function findFiles(dir, ext, out = []) {
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const p = path.join(dir, entry.name);
    if (entry.isDirectory()) findFiles(p, ext, out);
    else if (entry.name.endsWith(ext)) out.push(p);
  }
  return out;
}

const htmlSrc = fs.readFileSync(htmlPath, 'utf8');
const htmlKeys = new Set();
const attrRe = /data-i18n(?:-title|-placeholder|-aria)?="([^"]+)"/g;
let m;
while ((m = attrRe.exec(htmlSrc)) !== null) htmlKeys.add(m[1]);

const jsFiles = findFiles(path.join(root, 'web/public/js'), '.js');
const jsKeys = new Set();
const jsFn = /I18n\.t\(\s*'([^']+)'/g;
for (const f of jsFiles) {
  const s = fs.readFileSync(f, 'utf8');
  let mm;
  while ((mm = jsFn.exec(s)) !== null) jsKeys.add(mm[1]);
}

function diff(a, b) {
  return [...a].filter(k => !b.has(k)).sort();
}

const report = {
  'EN keys': en.size,
  'PL keys': pl.size,
  'HTML data-i18n keys': htmlKeys.size,
  'JS I18n.t literal keys': jsKeys.size,
  'Missing in EN (used in HTML/JS)': diff(new Set([...htmlKeys, ...jsKeys]), en),
  'Missing in PL (used in HTML/JS)': diff(new Set([...htmlKeys, ...jsKeys]), pl),
  'In EN but not PL': diff(en, pl),
  'In PL but not EN': diff(pl, en),
};

for (const [k, v] of Object.entries(report)) {
  if (Array.isArray(v)) {
    console.log(`\n## ${k} (${v.length})`);
    v.forEach(x => console.log('  - ' + x));
  } else {
    console.log(`${k}: ${v}`);
  }
}
