'use strict';

// Run with: node --test tests/launcher_config.test.cjs
//
// These are source-contract checks for the native launcher.  The launcher is
// built with the WDK toolchain, so exercising its configuration window in the
// offline Node lane is not practical; keep the user-visible contract close to
// the source and README instead.
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');

const source = fs.readFileSync(`${__dirname}/../zhapp.cpp`, 'utf8');
const rc = fs.readFileSync(`${__dirname}/../zhapp.rc`, 'utf8');
const resourceH = fs.readFileSync(`${__dirname}/../resource.h`, 'utf8');
const readme = fs.readFileSync(`${__dirname}/../README.md`, 'utf8');

function has(text, expression, message) {
  assert.match(text, expression, message);
}

test('no content argument opens the configuration screen instead of a picker', () => {
  has(source, /launcher.?config|configuration.?screen/i,
    'native source must retain an explicit launcher configuration-screen path');
  has(source, /!app\.options\.hasContent[\s\S]{0,1200}(?:config|configure|settings)/i,
    'the no-content branch must select configuration before starting content');
  has(readme, /(?:no|without) (?:a )?(?:content )?argument[\s\S]{0,180}(?:configuration|settings) (?:screen|window)/i,
    'README must describe the no-argument configuration screen');
  assert.doesNotMatch(source, /!options->hasContent[\s\S]{0,400}choose_content/i,
    'no-argument startup must not go straight to the legacy file picker');
});

test('renamed executable discovers adjacent matching content before configuration', () => {
  const helperStart = source.indexOf('static bool find_adjacent_content');
  const helperEnd = source.indexOf('static bool append_lifecycle_record', helperStart);
  assert.ok(helperStart >= 0 && helperEnd > helperStart,
    'native source must contain the adjacent-content resolver');
  const helper = source.slice(helperStart, helperEnd);
  has(helper, /GetModuleFileNameW/i,
    'adjacent discovery must derive the executable name from the running module');
  assert.match(helper, /L"\.zhapp"[\s\S]*L"\.happ"/i,
    'adjacent discovery must try .zhapp before .happ');
  has(helper, /GetFileAttributesW/i,
    'adjacent discovery must ignore missing content without opening a picker');
  has(source, /!app\.options\.hasContent[\s\S]{0,260}find_adjacent_content/i,
    'startup must try adjacent content before showing configuration');
  has(readme, /renamed executable[\s\S]{0,180}NAME\.zhapp[\s\S]{0,80}NAME\.happ/i,
    'README must document renamed-executable content discovery');
});

test('launcher settings are saved as one global configuration', () => {
  has(source, /(?:global|launcher)[ _-]?settings/i,
    'native source must name the persisted launcher settings');
  has(source, /(?:load|read)[A-Za-z_\s]*(?:global|launcher)[A-Za-z_\s]*(?:settings|config)|(?:global|launcher)[A-Za-z_\s]*(?:settings|config)[A-Za-z_\s]*(?:load|read)/i,
    'native source must load saved global launcher settings');
  has(source, /(?:save|write)[A-Za-z_\s]*(?:global|launcher)[A-Za-z_\s]*(?:settings|config)|(?:global|launcher)[A-Za-z_\s]*(?:settings|config)[A-Za-z_\s]*(?:save|write)/i,
    'native source must save global launcher settings');
  has(readme, /saved global settings|global settings/i,
    'README must explain that launcher defaults are persisted globally');
  has(readme, /%LOCALAPPDATA%/i,
    'README must identify the per-user settings location');
});

test('configuration exposes presentation and size choices without hiding them in dropdowns', () => {
  has(rc, /"Windowing mode"/i,
    'RC dialog must label the presentation choice as windowing mode');
  has(rc, /"Desktop window"/i,
    'RC dialog must expose desktop window as a visible choice');
  has(rc, /"Browser window"/i,
    'RC dialog must expose browser window as a visible choice');
  has(rc, /"Window size"/i,
    'RC dialog must label the size choice');
  has(rc, /"Manual size"/i,
    'RC dialog must expose manual size as a visible choice');
  has(rc, /"Maximized"/i,
    'RC dialog must expose maximized as a visible choice');
  has(rc, /"Full screen"/i,
    'RC dialog must expose full screen as a visible choice');
  assert.equal((rc.match(/COMBOBOX/g) || []).length, 1,
    'browser selection should be the only launcher dropdown');
  has(rc, /"Close"/i,
    'configuration dismissal must be labelled Close');
  has(source, /IDD_LAUNCHER_CONFIG/i,
    'launcher must be shown from the RC dialog resource');
  assert.doesNotMatch(source, /launcher_dialog_template/i,
    'launcher must not keep a code-generated dialog template');
});

test('configuration groups controls and explains itself up front', () => {
  has(resourceH, /#define\s+IDD_LAUNCHER_CONFIG\b/i,
    'resource header must declare the launcher dialog id');
  for (const id of ['ID_LAUNCHER_BROWSER', 'ID_LAUNCHER_PRESENTATION_APP',
    'ID_LAUNCHER_PRESENTATION_BROWSER', 'ID_LAUNCHER_WINDOW_EXPLICIT',
    'ID_LAUNCHER_WINDOW_MAXIMIZED', 'ID_LAUNCHER_WINDOW_FULLSCREEN',
    'ID_LAUNCHER_WIDTH', 'ID_LAUNCHER_HEIGHT', 'ID_LAUNCHER_REGISTER',
    'ID_LAUNCHER_OPEN', 'ID_LAUNCHER_SAVE']) {
    has(resourceH, new RegExp('#define\\s+' + id + '\\b'),
      `resource header must declare ${id}`);
    has(rc, new RegExp('\\b' + id + '\\b'),
      `RC dialog must place ${id}`);
  }
  assert.equal((rc.match(/GROUPBOX/g) || []).length, 3,
    'RC dialog must group browser, mode, and size controls');
  has(rc, /zhapp opens a local file/i,
    'RC dialog must carry the short intro sentence');
  has(resourceH, /#define\s+ID_LAUNCHER_INTRO\b/i,
    'resource header must declare the intro control id');
});

test('launcher can register per-user .zhapp and .happ double-click associations', () => {
  has(source, /register_zhapp_file_associations/i,
    'configuration must expose an extension-registration action');
  has(source, /HKEY_CURRENT_USER/i,
    'file associations must be registered per user');
  has(source, /Software\\\\Classes\\\\\.zhapp/i,
    'registration must write the .zhapp association');
  has(source, /Software\\\\Classes\\\\\.happ/i,
    'registration must write the .happ association');
  has(source, /shell\\\\open\\\\command/i,
    'registration must provide a double-click open command');
  has(source, /SHChangeNotify\(SHCNE_ASSOCCHANGED/i,
    'registration must notify Windows after changing associations');
});

test('bare .happ files follow the single HTML application path', () => {
  has(source, /wide_ascii_equal_ci\(dot, L"\.happ"\)/i,
    '.happ must be recognized as a single HTML file');
  has(source, /ascii_equal_ci\(dot, "\.happ"\)/i,
    '.happ must be served with the HTML MIME type');
  has(source, /L"\.happ"/i,
    '.happ must be accepted by the content picker and sidecar handling');
  has(readme, /single `\.happ`, `\.html`, or `\.htm`/i,
    'README must document bare .happ applications');
});

test('command-line browser, presentation, and window options are explicit', () => {
  for (const option of ['--browser', '--presentation', '--window']) {
    has(source, new RegExp(option.replace('-', '\\-'), 'i'),
      `native parser must accept ${option}`);
    has(readme, new RegExp(option.replace('-', '\\-'), 'i'),
      `README must document ${option}`);
  }
  has(readme, /--presentation\s+(?:app\|browser|<app\|browser>)/i,
    'README must document the presentation value syntax');
  has(readme, /--window\s+(?:explicit\|maximized\|fullscreen|<explicit\|maximized\|fullscreen>)/i,
    'README must document the window value syntax');
  has(source, /--app=/i, 'application presentation must use Chromium app mode');
  has(source, /CreateProcessW\(/i, 'explicit browser choices must launch safely');
  has(source, /ShellExecuteW\(/i, 'system-default browser mode must remain available');
});

test('application arguments use -- and are carried as repeated launch metadata', () => {
  has(source, /wcscmp\(argument, L"--"\)/i,
    'native parser must recognize the standard option terminator');
  has(source, /applicationArguments/i,
    'native options must retain application arguments separately');
  has(source, /zhapp_arg/i,
    'launch URL must carry application arguments with a dedicated key');
  has(source, /append_url_encoded/i,
    'application arguments must be URL-encoded before entering the fragment');
  has(readme, /zhapp\.exe\s+markdownEditor\.zhapp\s+--\s+agents\.md/i,
    'README must show the editor-style application argument invocation');
  has(readme, /URLSearchParams[\s\S]{0,220}getAll\(['"]zhapp_arg['"]\)/i,
    'README must document ordered repeated argument retrieval');
});

test('file associations can pass the selected path as an application argument', () => {
  has(source, /trailing bare positional argument/i,
    'native parser must explain association-friendly trailing arguments');
  has(source, /applicationArgumentMode/i,
    'native parser must keep arguments after -- separate from launcher options');
  has(source, /L"\\"%s\\" \\"%%1\\""/i,
    'registered file associations must continue passing the selected path');
  has(readme, /"zhapp\.exe"\s+"markdownEditor\.zhapp"\s+--\s+"%1"/i,
    'README must document the quoted Windows association form');
});

test('manifest accepts explicit, maximized, and fullscreen window values', () => {
  has(source, /["']explicit["']/i,
    'native manifest handling must include window=explicit');
  has(source, /["']maximized["']/i,
    'native manifest handling must include window=maximized');
  has(source, /["']fullscreen["']/i,
    'native manifest handling must include window=fullscreen');
  has(readme, /window=(?:explicit|maximized|fullscreen)/i,
    'README must show the exact manifest window key');
  has(readme, /explicit[\s\S]{0,100}maximized[\s\S]{0,100}fullscreen/i,
    'README must enumerate all manifest window values');
});

test('resolution precedence is command line, then manifest, then global defaults', () => {
  has(source, /(?:resolve|effective|launcher.?settings|global.?settings)/i,
    'native source must contain the launcher-setting resolution path');
  has(readme, /command-line settings take precedence over manifest values[\s\S]*manifest window values take precedence over the saved global window setting/i,
    'README must state launcher-setting precedence');
});

test('launcher configuration has no recently-used or per-application settings', () => {
  assert.doesNotMatch(source, /SHAddToRecentDocs|\bMRU\b|recentFiles|perAppSettings|perApplicationSettings/i,
    'native launcher must not add recent or per-application state mechanisms');
  has(readme, /no recently-used\s+list and no per-application settings/i,
    'README must explicitly document the absence of recent/per-app state');
  has(readme, /single global settings|one global\s+per-user settings|one global\s+settings/i,
    'README must state the single-global-settings model');
});

test('tabless is an explicit adjacent-executable browser choice', () => {
  has(source, /BROWSER_TABLESS/, 'native source must define the tabless browser choice');
  has(source, /L"tabless"/, 'native parser and saved settings must use the name tabless');
  has(source, /L"tabless\.exe"/,
    'tabless.exe must be looked up by file name');
  const finder = source.slice(source.indexOf('static bool find_browser_executable'),
    source.indexOf('static bool browser_command_line'));
  has(finder, /BROWSER_TABLESS[\s\S]{0,400}GetModuleFileNameW/,
    'tabless must be located beside the running zhapp.exe');
  assert.doesNotMatch(finder.slice(finder.indexOf('BROWSER_TABLESS'),
    finder.indexOf('BROWSER_EDGE')), /SearchPathW/,
    'tabless must not be searched for on PATH');
  has(source, /BROWSER_TABLESS\)\s*app->options\.launcher\.presentation = PRESENTATION_APP/,
    'tabless must always use application presentation');
  has(source, /L"TablessMain"/, 'the window watch must recognize the tabless window class');
  has(readme, /--browser automatic\|edge\|chrome\|default\|tabless/,
    'README must document the tabless value');
});

test('configuration buttons align on one row grouped into setup (left) and use (right)', () => {
  const buttons = [
    ['Register', /PUSHBUTTON\s+"Register \.zhapp\/\.happ\.\.\.",\s*ID_LAUNCHER_REGISTER,\s*(\d+),\s*(\d+)/],
    ['Save defaults', /PUSHBUTTON\s+"Save defaults",\s*ID_LAUNCHER_SAVE,\s*(\d+),\s*(\d+)/],
    ['Open file', /DEFPUSHBUTTON\s+"Open file\.\.\.",\s*ID_LAUNCHER_OPEN,\s*(\d+),\s*(\d+)/],
    ['Close', /PUSHBUTTON\s+"Close",\s*IDCANCEL,\s*(\d+),\s*(\d+)/],
  ];
  const parsed = buttons.map(([name, re]) => {
    const m = rc.match(re);
    assert.ok(m, `RC dialog must declare ${name} button`);
    return { name, x: Number(m[1]), y: Number(m[2]) };
  });
  const rowY = parsed[0].y;
  for (const b of parsed) {
    assert.equal(b.y, rowY, `${b.name} button must share the single bottom row`);
  }
  assert.ok(parsed[0].x < parsed[1].x && parsed[1].x < parsed[2].x && parsed[2].x < parsed[3].x,
    'buttons must be ordered left-to-right: Register, Save defaults, Open file..., Close');
  has(rc, /SS_ETCHEDHORZ/, 'RC dialog must separate settings from the bottom button bar');
});

test('configuration explains windowing modes inline and browser choices in the dropdown', () => {
  for (const id of ['ID_LAUNCHER_PRESENTATION_APP_DESC',
    'ID_LAUNCHER_PRESENTATION_BROWSER_DESC',
    'ID_LAUNCHER_WIDTH_LABEL', 'ID_LAUNCHER_HEIGHT_LABEL']) {
    has(resourceH, new RegExp('#define\\s+' + id + '\\b'),
      `resource header must declare ${id}`);
    has(rc, new RegExp('\\b' + id + '\\b'),
      `RC dialog must place ${id}`);
  }
  has(rc, /no tabs or address bar/i,
    'Desktop window description must explain app-window chrome');
  has(rc, /address bar and toolbars/i,
    'Browser window description must explain normal browser chrome');
  has(source, /Automatic \(uses Microsoft Edge if installed, otherwise Google Chrome\)/,
    'Automatic browser entry must include its inline explanation');
  has(source, /CBN_SELCHANGE[\s\S]{0,120}launcher_update_dialog_state/,
    'changing the browser dropdown must synchronize mode/size availability');
});

test('current version (0.5) is surfaced in the config title bar and tray info popup', () => {
  has(rc, /FILEVERSION\s+0,5,0,0/, 'FILEVERSION must be bumped to 0.5');
  has(rc, /VALUE\s+"ProductVersion",\s*"0\.5\\0"/, 'ProductVersion must be 0.5');
  has(source, /format_launcher_title[\s\S]{0,200}SetWindowTextW\(window,\s*title\)/,
    'launcher dialog must populate its title bar with the version');
  const showInfoStart = source.indexOf('static void show_info(');
  const showInfoEnd = source.indexOf('static bool build_launch_url(', showInfoStart);
  assert.ok(showInfoStart >= 0 && showInfoEnd > showInfoStart,
    'native source must contain show_info');
  const showInfo = source.slice(showInfoStart, showInfoEnd);
  has(showInfo, /format_version_line/, 'tray info popup must read the current version');
  has(showInfo, /L"Version: %s\\nHTML file:/,
    'single-file tray info popup must prepend Version');
  has(showInfo, /L"Version: %s\\nArchive:/,
    'archive tray info popup must prepend Version');
  has(source, /ID_TRAY_OPEN,\s*L"\(re\)Open app in browser"/,
    'tray menu must label the browser reopen item clearly');
  has(source, /ID_TRAY_INFO,\s*L"Show Info\.\.\."/,
    'tray menu must label the info item Show Info...');
});
