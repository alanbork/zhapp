'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const test = require('node:test');

const root = `${__dirname}/..`;
const cpp = fs.readFileSync(`${root}/zhapp.cpp`, 'utf8');
const manifest = fs.readFileSync(`${root}/zhapp.manifest`, 'utf8');
const resource = fs.readFileSync(`${root}/zhapp.rc`, 'utf8');
const generator = fs.readFileSync(`${root}/scripts/generate_icon.py`, 'utf8');

test('native app declares high DPI awareness and embeds the Z icon', () => {
  assert.match(manifest, /<dpiAware[^>]*>true<\/dpiAware>/);
  assert.match(resource, /IDI_ZHAPP\s+ICON\s+"zhapp\.ico"/);
  assert.match(resource, /RT_MANIFEST\s+"zhapp\.manifest"/);
  assert.match(cpp, /LoadIconW\(app->instance, MAKEINTRESOURCEW\(IDI_ZHAPP\)\)/);
  assert.match(cpp, /windowClass\.hIcon\s*=\s*LoadIconW/);
});

test('Z icon generator contains the expected Windows resolutions', () => {
  assert.match(generator, /SIZES\s*=\s*\(16, 24, 32, 48, 64, 128, 256\)/);
  assert.match(generator, /white Z on a blue\s+rounded square/);
});
