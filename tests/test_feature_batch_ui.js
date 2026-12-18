/* Behavioral coverage for the 0.14 feature-batch browser controls.
 *
 * The real web/js/app.js is driven under a small DOM shim with a recording
 * api() so every control is exercised through its actual on-page handler, not
 * by grepping source text: LED idle/sleep + output/music diagnostics, nursery
 * sounds, USB Opus capability gating, the recent-voice ring (collection,
 * detail, clear, stale/generation ownership), the Simulation latency alias and
 * the network recovery panel (opt-in auto fallback, owner-prepared secret,
 * stop). web/js/setup.js is driven in its own context for the configured-device
 * captive recovery flow: sign-in then a Wi-Fi-only page, never account
 * creation. Escaped output is asserted too.
 */
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ROOT = path.resolve(__dirname, '..');
const failures = [];
function check(ok, message) {
    if (ok) { console.log('  ok: ' + message); return true; }
    failures.push(message);
    console.error('  FAIL: ' + message);
    return false;
}
function checkEqual(actual, expected, message) {
    return check(actual === expected, `${message} (expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)})`);
}
function has(haystack, needle, message) {
    return check(String(haystack).includes(needle), message);
}

/* ---------------------------------------------------------------- DOM shim */

function makeClassList() {
    const set = new Set();
    return {
        add: c => set.add(c), remove: c => set.delete(c),
        toggle: (c, on) => { const want = on === undefined ? !set.has(c) : !!on; want ? set.add(c) : set.delete(c); return want; },
        contains: c => set.has(c), _set: set
    };
}
function makeElement(id) {
    const el = {
        id, innerHTML: '', textContent: '', value: '', checked: false, disabled: false, hidden: false,
        type: '', title: '', required: false, isConnected: true,
        classList: makeClassList(), style: { setProperty() {} }, dataset: {},
        onclick: null, oninput: null, onchange: null, onsubmit: null, ontoggle: null,
        addEventListener() {}, appendChild() {}, remove() {}, focus() {}, scrollIntoView() {},
        setAttribute() {}, removeAttribute() {}, getAttribute() { return null; },
        querySelector: () => null, querySelectorAll: () => [],
        closest: () => null
    };
    el.parentElement = { querySelector: () => el };
    return el;
}

const elements = new Map();
const content = makeElement('content');
const nav = makeElement('nav');
const body = makeElement('body');
globalThis.document = {
    querySelector(s) {
        if (s === '#content') return content;
        if (s === '#nav') return nav;
        if (s === 'body') return body;
        if (s.startsWith('#')) {
            const id = s.slice(1);
            if (!elements.has(id)) elements.set(id, makeElement(id));
            return elements.get(id);
        }
        return makeElement(s);
    },
    querySelectorAll: () => [],
    createElement: tag => makeElement(tag),
    addEventListener() {}, body, activeElement: null
};
function $app(id) { return document.querySelector(id); }

globalThis.window = { addEventListener() {} };
globalThis.location = { pathname: '/', hash: '', host: 'fake-device' };
globalThis.history = { pushState() {}, replaceState() {} };
function storage() {
    const m = new Map();
    return { getItem: k => (m.has(k) ? m.get(k) : null), setItem: (k, v) => m.set(k, String(v)),
        removeItem: k => m.delete(k), clear: () => m.clear(), _map: m };
}
globalThis.localStorage = storage();
globalThis.sessionStorage = storage();
globalThis.confirm = () => true;
globalThis.prompt = () => 'secret';
globalThis.Blob = function (parts) { this.parts = parts; };
globalThis.URL = { createObjectURL: () => 'blob:unused', revokeObjectURL() {} };
/* Every request runs through the shipped api() helper, which calls this
   recording fetch, so the tests assert the exact fetch options (method, headers,
   body) the helper builds. The dashboard's own startup fetch is left pending
   until the route fixtures exist so no startup view can overwrite the page. */
const fetchCalls = [];
let routes = {};
let requestsReady = false;
globalThis.fetch = (url, opt = {}) => {
    if (!requestsReady) return new Promise(() => {});
    const path = String(url).replace(/^\/api\/v1/, '');
    const method = (opt && opt.method) || 'GET';
    fetchCalls.push({
        path, method, headers: Object.assign({}, opt && opt.headers),
        body: opt && opt.body ? String(opt.body) : null
    });
    const route = routes[path] ? routes[path] : defaultRoute(path, method);
    const data = typeof route === 'function' ? route(method, opt) : route;
    return Promise.resolve(data).then(value => ({
        ok: true, status: 200, json: async () => ({ ok: true, data: value })
    }));
};

function runApp() {
    vm.runInThisContext('state', { filename: 'app.js' });
}
vm.runInThisContext(fs.readFileSync(path.join(ROOT, 'web/js/app.js'), 'utf8'), { filename: 'app.js' });
/* index.html loads these after app.js; load the real browser files so the page
   lifecycle handlers under test are the shipped ones. */
for (const file of ['web/js/bluetooth.js', 'web/js/integrations-ui.js', 'web/js/privacy-ui.js']) {
    vm.runInThisContext(fs.readFileSync(path.join(ROOT, file), 'utf8'), { filename: file });
}
const state = vm.runInThisContext('state');
const ledPage = vm.runInThisContext('ledPage');
const audioPage = vm.runInThisContext('audioPage');
const nurseryPage = vm.runInThisContext('nurseryPage');
const pageFromLocation = vm.runInThisContext('pageFromLocation');
const navItems = vm.runInThisContext('navItems');
const networkPage = vm.runInThisContext('networkPage');
const devicePage = vm.runInThisContext('devicePage');
const newsHtml = vm.runInThisContext('newsHtml');
const newsSettingsPanel = vm.runInThisContext('newsSettingsPanel');
const deviceArt = vm.runInThisContext('deviceProduct');
for (const product of ['radar', 'biscuit']) {
    checkEqual(deviceArt({product, model:'MT8163'}).image, `/assets/devices/${product}.png`, 'target artwork: ' + product);
}
for (const [model, image] of [['Amazon Echo (2nd generation)', 'devices/radar'], ['radar_puffin','devices/radar'], ['Amazon Echo Dot (2nd generation)','devices/biscuit'], ['amzn,biscuit-pvt','devices/biscuit'], ['MT8163','device'], ['Echo Plus','device']]) {
    checkEqual(deviceArt({model}).image, `/assets/${image}.png`, 'board artwork: ' + model);
}
const systemPage = vm.runInThisContext('systemPage');
const bindVoiceHistory = vm.runInThisContext('bindVoiceHistory');
const voiceHistoryLoad = vm.runInThisContext('voiceHistoryLoad');
const voiceHistoryDetail = vm.runInThisContext('voiceHistoryDetail');
const voiceHistoryClear = vm.runInThisContext('voiceHistoryClear');
const voiceTurnTime = vm.runInThisContext('voiceTurnTime');
const simHistoryLoad = vm.runInThisContext('simHistoryLoad');
const recoveryPanel = vm.runInThisContext('recoveryPanel');

/* ------------------------------------------------------------- api recorder */

function defaultRoute(path, method) {
    if (path === '/led') return LED;
    if (path === '/buttons') return BUTTONS;
    if (path === '/audio') return AUDIO;
    if (path === '/baby-monitor') return { sources: [] };
    if (path === '/network') return NETWORK;
    if (path === '/status') return { device_state: 'online', uptime_seconds: 1 };
    if (path === '/device') return { name: 'LibreEcho', hostname: 'libreecho', os_version: '0.14.0', room: 'Kitchen <b>' };
    if (path === '/system/features') return {};
    if (path === '/system/update') return { supported: false };
    if (path === '/assistant/latency') return { turns: [], history_generation: 1 };
    if (path === '/assistant/history') return method === 'DELETE' ? {} : { turns: [], history_generation: 1 };
    if (path.startsWith('/storage/usb')) return USB;
    if (path === '/wake-word') return {};
    if (path === '/voice-pipeline') return {};
    return {};
}
/* The recording fetch above is the request log: path, method, parsed body and
   the headers the shipped api() helper built (this is where CSRF is checked). */
const apiCalls = fetchCalls;
function callsFor(path, method) { return apiCalls.filter(c => c.path === path && (!method || c.method === method)); }
function lastBody(path, method) { const c = callsFor(path, method); return c.length ? (c[c.length - 1].body ? JSON.parse(c[c.length - 1].body) : null) : null; }

/* --------------------------------------------------------------- fixtures */

const LED = {
    idle_mode: 'indicator', idle_auto_off_minutes: 10, idle_asleep: true,
    sleep_light: { mode: 'pulse', active: true, brightness: 8, period_ms: 8000, timer_minutes: 120, remaining_ms: 600000, restore_on_boot: true },
    output: { effective_brightness: 12, frame_load: 900, max_load: 1000, limited: true, slew_limited: false },
    music: { active: true, grammar: 'pulse', effect: 'kaleidoscope', session: 7 },
    colour: { r: 10, g: 20, b: 30 }, brightness: 50, visualizer_enabled: true,
    pixels: Array.from({ length: 12 }, () => ({ r: 5, g: 6, b: 7 })),
    night: { enabled: false, active: false, start_minute: 1320, end_minute: 420 },
    profiles: {}
};
const BUTTONS = { short_press: 'Start listening', long_press: 'Open pairing mode', hardware_mute: true, action: 'sound', action_sounds: '', action_brightness: 70, mute_brightness: 60, tones: true };
const AUDIO = {
    volume: 40, notification_volume: 50, microphone_gain: 60, microphone_muted: false, startup_sound: true,
    amplifier_on: true, output_available: true, tts_voice: 'southern-female', tts_voices: [],
    noise: { active: false, source: 'brown', bed: 'none', tempo: 60, fade_seconds: 0, level: 40, remaining_seconds: -1 }
};
const NETWORK = {
    state: 'connected', connectivity: 'healthy', ssid: 'HomeNet', signal: 80, hostname: 'libreecho', dhcp: true,
    ip: '192.168.1.10', gateway: '192.168.1.1', dns: '192.168.1.1', internet: true, ssh: false,
    api_lan: false, api_lan_effective: false, api_lan_forced: false, gateway_reachable: true,
    recovery: {
        mode: 'off', trigger: 'none', available: true, ssid: 'LibreEcho-Setup-1234', reason: '', error: '',
        secret_available: false, led_owner: null, enabled: false, net_configured: true, auto_enabled: false,
        auto_timeout_ms: 120000, auto_pending: false, auto_countdown_ms: 0, rate_count: 0, children: 0,
        psk_path: '/data/libreecho/config/recovery-psk'
    }
};
const USB = {
    present: true, mounted: true, device: 'sda', partition: 'sda1', filesystem: 'vfat',
    size_bytes: 1000, used_bytes: 100, free_bytes: 900, rel_path: '', playable_formats: ['mp3'],
    entries: [{ name: 'song.mp3', directory: false, size_bytes: 10 }, { name: 'clip.opus', directory: false, size_bytes: 20 }, { name: 'tune.ogg', directory: false, size_bytes: 30 }]
};

/* The route fixtures above exist now; let the recording fetch answer requests
   the page tests make. The dashboard's startup fetch stays pending (it was
   issued before this flag flipped), as before. */
requestsReady = true;

function resetCalls() { apiCalls.length = 0; }
function resetDom() { elements.clear(); content.innerHTML = ''; }
async function settle(ms = 3) { await new Promise(r => setTimeout(r, ms)); }
function clearTimers() { clearTimeout(state.timer); clearTimeout(state.lampTimer); }

/* ------------------------------------------------------------------ cases */

async function caseLedControls() {
    resetDom(); resetCalls();
    state.page = 'LED & Buttons'; state.renderGeneration++;
    await ledPage();
    clearTimers();
    const html = content.innerHTML;
    has(html, 'Idle behaviour', 'LED page renders the idle-behaviour control');
    has(html, 'Sleep light', 'LED page renders the sleep-light control');
    has(html, 'Output limiting', 'LED page renders the output-limiting diagnostics');
    has(html, 'Music visualiser', 'LED page renders the music diagnostics');
    has(html, 'kaleidoscope', 'music diagnostics show the reported effect');
    check(!html.includes('effective_brightness'), 'output diagnostics render values, not raw field names');
    has(html, 'Frame limited', 'output limiting labels the frame-limited verdict');
    check(/<option value="indicator" selected>/.test(html), 'idle mode renders the current value selected');
    check(/<option value="aurora"/.test(html), 'idle mode offers the aurora option');
    check(/<option value="pulse" selected>/.test(html), 'sleep mode renders the current value selected');

    check(/<option value="10" selected>/.test(html), 'idle auto-off renders the stored time selected (#323)');
    has(html, 'Mute, setup and errors always show', 'idle auto-off states what is never suppressed');
    has(html, 'The idle light is off now.', 'idle auto-off reports when the light is currently off');
    $app('#led-idle-mode').value = 'aurora';
    $app('#led-idle-auto-off').value = '30';
    await $app('#save-led-idle').onclick();
    clearTimers();
    checkEqual(JSON.stringify(lastBody('/led/idle', 'PUT')), JSON.stringify({ mode: 'aurora', auto_off_minutes: 30 }), 'saving aurora idle behaviour PUTs the mode and auto-off time');
    $app('#led-idle-mode').value = 'always';
    $app('#led-idle-auto-off').value = '30';
    await $app('#save-led-idle').onclick();
    clearTimers();
    checkEqual(JSON.stringify(lastBody('/led/idle', 'PUT')), JSON.stringify({ mode: 'always', auto_off_minutes: 30 }), 'saving idle behaviour PUTs the mode and auto-off time');

    $app('#led-sleep-mode').value = 'solid';
    $app('#led-sleep-brightness').value = '4';
    $app('#led-sleep-period').value = '5000';
    $app('#led-sleep-timer').value = '60';
    $app('#led-sleep-restore').checked = true;
    await $app('#save-led-sleep').onclick();
    clearTimers();
    checkEqual(JSON.stringify(lastBody('/led/sleep', 'PUT')),
        JSON.stringify({ mode: 'solid', brightness: 4, period_ms: 5000, timer_minutes: 60, restore_on_boot: true }),
        'saving the sleep light PUTs mode/brightness/period/timer/restore');

    /* Out-of-range brightness is rejected client-side, not silently clamped. */
    resetCalls();
    $app('#led-sleep-brightness').value = '25';
    await $app('#save-led-sleep').onclick();
    clearTimers();
    checkEqual(callsFor('/led/sleep', 'PUT').length, 0, 'an out-of-range sleep brightness is rejected without a request');
}

async function caseActionButtonNoise() {
    /* The action button can be a sleep-sound switch (LibreEcho-Platform#253). */
    resetDom(); resetCalls();
    state.page = 'LED & Buttons'; state.renderGeneration++;
    await ledPage(); clearTimers();
    has(content.innerHTML, '<option >Sleep sound on/off</option>', 'Action button offers Sleep sound on/off');
    has(content.innerHTML, 'starts white noise that plays until the next press', 'the help text explains the toggle');
    $app('#action-behaviour').value = 'Sleep sound on/off';
    await $app('#save-buttons').onclick();
    clearTimers();
    const body = lastBody('/buttons', 'PUT');
    checkEqual(body && body.action, 'noise', 'saving Sleep sound on/off PUTs action "noise"');

    routes['/buttons'] = Object.assign({}, BUTTONS, { action: 'noise' });
    resetDom();
    state.page = 'LED & Buttons'; state.renderGeneration++;
    await ledPage(); clearTimers();
    delete routes['/buttons'];
    has(content.innerHTML, '<option selected>Sleep sound on/off</option>', 'a saved "noise" action shows as Sleep sound on/off');
}

/* #372: Start listening and Play / pause are real, and a long press can do
   something of its own. The old free-text short/long-press selects are gone. */
async function caseActionButtonLongPress() {
    resetDom(); resetCalls();
    state.page = 'LED & Buttons'; state.renderGeneration++;
    await ledPage(); clearTimers();
    const html = content.innerHTML;
    check(!html.includes('placeholders'), 'Start listening and Play / pause are no longer described as placeholders');
    check(!html.includes('id="short-action"') && !html.includes('id="long-action"'), 'the unwired short/long-press selects are gone');
    has(html, 'Action button long press', 'a long-press select is offered');
    has(html, '<option selected>Same as a short press</option>', 'with no saved long press it defaults to Same as a short press');
    $app('#action-behaviour').value = 'Start listening';
    $app('#action-long').value = 'Play / pause';
    await $app('#save-buttons').onclick();
    clearTimers();
    const body = lastBody('/buttons', 'PUT');
    checkEqual(body && body.action, 'listen', 'saving Start listening PUTs action "listen"');
    checkEqual(body && body.action_long, 'playpause', 'saving a Play / pause long press PUTs action_long "playpause"');
    check(body && !('short_press' in body) && !('long_press' in body), 'the legacy strings are no longer sent');

    routes['/buttons'] = Object.assign({}, BUTTONS, { action: 'playpause', action_long: 'listen' });
    resetDom();
    state.page = 'LED & Buttons'; state.renderGeneration++;
    await ledPage(); clearTimers();
    delete routes['/buttons'];
    has(content.innerHTML, '<option selected>Play / pause</option>', 'a saved "playpause" action shows as Play / pause');
    has(content.innerHTML, '<option selected>Start listening</option>', 'a saved "listen" long press shows as Start listening');
}

async function caseLedDiagnosticsEscaped() {
    resetDom(); resetCalls();
    routes['/led'] = Object.assign({}, LED, { music: { active: true, grammar: '<img src=x onerror=1>', effect: 'ok', session: 3 } });
    state.page = 'LED & Buttons'; state.renderGeneration++;
    await ledPage(); clearTimers();
    routes['/led'] = null;
    const html = content.innerHTML;
    has(html, '&lt;img src=x onerror=1&gt;', 'music grammar text is escaped in the diagnostics');
    check(!html.includes('<img src=x'), 'music grammar cannot inject markup');
}

/* #63: the Audio page only offers the local voice picker when the on-device
   engine speaks. Over Wyoming or Home Assistant it shows the real voice and
   where it is set, and offers no Save that would be a silent no-op. */
async function caseAnnouncementVoiceFollowsEngine() {
    const saved = { tts_engine: AUDIO.tts_engine, tts_voice: AUDIO.tts_voice, tts_voices: AUDIO.tts_voices };
    try {
        Object.assign(AUDIO, { tts_engine: 'sherpa', tts_voice: 'northern-male',
            tts_voices: [{ id: 'southern-female', name: 'Southern English — female' }, { id: 'northern-male', name: 'Northern English — male' }] });
        resetDom(); resetCalls();
        state.page = 'Audio'; state.renderGeneration++;
        await audioPage(); clearTimers();
        let html = content.innerHTML;
        has(html, 'id="tts-voice"', 'local engine: voice picker is offered');
        has(html, '<option value="northern-male" selected>', 'local engine: the loaded voice is selected');
        has(html, 'id="save-voice"', 'local engine: voice Save is offered');
        check(!html.includes('British voice'), 'voice copy no longer claims every voice is British');
        $app('#tts-voice').value = 'southern-female';
        await $app('#save-voice').onclick(); clearTimers();
        checkEqual(JSON.stringify(lastBody('/audio', 'PUT')), JSON.stringify({ tts_voice: 'southern-female' }), 'local engine: Save PUTs the chosen voice');

        Object.assign(AUDIO, { tts_engine: 'wyoming', tts_voice: 'en_US-hfc_female-<b>medium',
            tts_voices: [{ id: 'en_US-hfc_female-<b>medium', name: 'en_US-hfc_female-<b>medium' }] });
        resetDom(); resetCalls();
        state.page = 'Audio'; state.renderGeneration++;
        await audioPage(); clearTimers();
        html = content.innerHTML;
        check(!html.includes('id="tts-voice"'), 'Wyoming engine: no local voice picker');
        check(!html.includes('id="save-voice"'), 'Wyoming engine: no no-op voice Save');
        has(html, 'en_US-hfc_female-&lt;b&gt;medium', 'Wyoming engine: shows the voice that really speaks, escaped');
        has(html, 'Wyoming server', 'Wyoming engine: names the engine');
        has(html, 'data-voice-page="Integrations"', 'Wyoming engine: links to where the voice is set');

        Object.assign(AUDIO, { tts_engine: 'home-assistant', tts_voice: '', tts_voices: [] });
        resetDom(); resetCalls();
        state.page = 'Audio'; state.renderGeneration++;
        await audioPage(); clearTimers();
        html = content.innerHTML;
        check(!html.includes('id="tts-voice"') && !html.includes('id="save-voice"'), 'Home Assistant engine: no local voice picker or Save');
        has(html, 'Home Assistant Assist pipeline', 'Home Assistant engine: says where the voice is chosen');
        checkEqual(callsFor('/audio', 'PUT').length, 0, 'rendering never writes a voice');
    } finally {
        Object.assign(AUDIO, saved);
    }
}

/* #24: the SSH switch says when the image has no SSH, and reports what the
   supervisor is really doing; older daemons that send neither field get no note. */
async function caseSshStatusNote() {
    const saved = { ssh_available: NETWORK.ssh_available, ssh_state: NETWORK.ssh_state };
    try {
        Object.assign(NETWORK, { ssh_available: false, ssh_state: 'unavailable' });
        resetDom(); resetCalls(); state.page = 'Network'; state.renderGeneration++;
        await networkPage(); clearTimers();
        has(content.innerHTML, 'SSH is not included in this build.', 'an image without SSH says so');
        check(/id="ssh"[^>]*disabled/.test(content.innerHTML), 'the SSH switch is disabled when the image has no SSH');
        Object.assign(NETWORK, { ssh_available: true, ssh_state: 'waiting-for-valid-webui-users' });
        resetDom(); state.renderGeneration++;
        await networkPage(); clearTimers();
        has(content.innerHTML, 'remove them to use SSH', 'a waiting SSH explains reserved account names');
        check(!/id="ssh"[^>]*disabled/.test(content.innerHTML), 'the SSH switch is usable when the image has SSH');
        Object.assign(NETWORK, { ssh_available: true, ssh_state: '<img src=x>' });
        resetDom(); state.renderGeneration++;
        await networkPage(); clearTimers();
        check(!content.innerHTML.includes('<img src=x>'), 'an unknown SSH state is escaped');
        delete NETWORK.ssh_available; delete NETWORK.ssh_state;
        resetDom(); state.renderGeneration++;
        await networkPage(); clearTimers();
        check(!content.innerHTML.includes('SSH is'), 'an older daemon without SSH status gets no note');
    } finally {
        Object.assign(NETWORK, saved);
        if (saved.ssh_available === undefined) delete NETWORK.ssh_available;
        if (saved.ssh_state === undefined) delete NETWORK.ssh_state;
    }
}

/* #27: recovery / reflash mode reuses the one-shot reboot-bootloader path,
   with both confirmation headers, in its own panel away from the destructive
   power actions. */
async function caseRecoveryMode() {
    resetDom(); resetCalls();
    state.page = 'Device'; state.renderGeneration++;
    await devicePage(); clearTimers();
    const html = content.innerHTML;
    has(html, 'Recovery and reflash', 'Device page renders the recovery and reflash panel');
    has(html, 'without opening the case', 'the panel says no case opening is needed');
    has(html, 'LibreEcho itself is not changed', 'the panel says only a one-time flag is set');
    has(html, 'hold the mute button', 'the panel gives the hardware fallback');
    const power = html.slice(html.indexOf('Power controls'), html.indexOf('Recovery and reflash'));
    check(!power.includes('power-bootloader'), 'recovery mode is not among the destructive power buttons');
    await $app('#power-bootloader').onclick(); clearTimers();
    const call = callsFor('/system/reboot-bootloader', 'POST')[0];
    check(!!call, 'the button POSTs the existing reboot-bootloader action');
    check(call && call.headers['X-LibreEcho-Confirm'] === 'confirm-device-action', 'the request carries the confirm header');
    check(call && call.headers['X-LibreEcho-CSRF'] !== undefined, 'the request carries the CSRF header');
    checkEqual(callsFor('/system/factory-reset').length + callsFor('/system/reboot').length, 0, 'no other power action is sent');
}

/* #188: the System page offers the setup colour scheme, saved on the device,
   and the header light/dark button also saves the choice on the device. */
async function caseAppearance() {
    routes['/ui/preferences'] = method => (method === 'GET' ? { ui_theme: 'setup', color_mode: 'dark' } : {});
    const savedUpdate = routes['/system/update'];
    routes['/system/update'] = { supported: true, current_slot: 'a', inactive_slot: 'b', state: 'idle', progress: 0, channel: 'stable', latest_version: '0.14.0', automatic_updates: false, rollback_available: false, source_reachable: 'true' };
    try {
        resetDom(); resetCalls();
        state.page = 'System'; state.renderGeneration++;
        await systemPage(); await settle(5); clearTimers();
        const html = content.innerHTML;
        has(html, 'Appearance', 'System page renders the Appearance panel');
        check(/id="ui-theme-setup"[^>]*checked/.test(html), 'the saved setup theme renders switched on');
        $app('#ui-theme-setup').checked = false;
        await $app('#save-appearance').onclick(); clearTimers();
        checkEqual(JSON.stringify(lastBody('/ui/preferences', 'PUT')), JSON.stringify({ ui_theme: 'classic' }), 'saving PUTs the chosen theme');
        const put = callsFor('/ui/preferences', 'PUT')[0];
        check(put && put.headers['X-LibreEcho-CSRF'] !== undefined, 'the appearance PUT carries the CSRF header');
        resetCalls();
        routes['/ui/preferences'] = () => { throw new Error('unavailable'); };
        state.renderGeneration++;
        await systemPage(); await settle(5); clearTimers();
        check(!content.innerHTML.includes('id="save-appearance"'), 'an older daemon without preferences shows no Appearance panel');
    } finally {
        delete routes['/ui/preferences'];
        if (savedUpdate === undefined) delete routes['/system/update']; else routes['/system/update'] = savedUpdate;
    }
}

/* #170: the System page switches the owner's local services and shows their state. */
async function caseLocalServices() {
    routes['/local-services'] = method => (method === 'GET'
        ? { available: true, enabled: true, path_safe: true, state: 'running', services: [{ name: 'dropbear', state: 'running' }, { name: '<b>x', state: 'failed' }] }
        : {});
    const savedUpdate = routes['/system/update'];
    routes['/system/update'] = { supported: true, current_slot: 'a', inactive_slot: 'b', state: 'idle', progress: 0, channel: 'stable', latest_version: '0.14.0', automatic_updates: false, rollback_available: false, source_reachable: 'true' };
    try {
        resetDom(); resetCalls();
        state.page = 'System'; state.renderGeneration++;
        await systemPage(); await settle(5); clearTimers();
        const html = content.innerHTML;
        has(html, 'Local services', 'System page renders the local services panel');
        check(/id="local-services"[^>]*checked/.test(html), 'the switch reflects the device state');
        has(html, '<dt>dropbear</dt>', 'services are listed by name');
        check(!html.includes('<b>x'), 'service names are escaped');
        $app('#local-services').checked = false;
        await $app('#save-local-services').onclick(); clearTimers();
        checkEqual(JSON.stringify(lastBody('/local-services', 'PUT')), JSON.stringify({ enabled: false }), 'saving PUTs the switch');
        routes['/local-services'] = () => ({ available: false, enabled: false, path_safe: true, state: 'unavailable', services: [] });
        resetDom(); state.renderGeneration++;
        await systemPage(); await settle(5); clearTimers();
        check(/id="local-services"[^>]*disabled/.test(content.innerHTML), 'the switch is disabled when the build has no supervisor');
    } finally {
        delete routes['/local-services'];
        if (savedUpdate === undefined) delete routes['/system/update']; else routes['/system/update'] = savedUpdate;
    }
}

/* #64: the optional room is edited on the Device page and saved on its own,
   so it works whatever the assistant's state; bad input never reaches the API. */
async function caseDeviceRoom() {
    resetDom(); resetCalls();
    state.page = 'Device'; state.renderGeneration++;
    await devicePage(); clearTimers();
    const html = content.innerHTML;
    has(html, 'id="room"', 'Device page renders the room field');
    has(html, 'value="Kitchen &lt;b&gt;"', 'the stored room is shown, escaped');
    has(html, 'maxlength="48"', 'the room field is bounded to the server limit');
    has(html, 'id="save-room"', 'the room has its own Save');
    $app('#room').value = '  Living room  ';
    await $app('#save-room').onclick(); clearTimers();
    checkEqual(JSON.stringify(lastBody('/device', 'PUT')), JSON.stringify({ room: 'Living room' }), 'Save PUTs the trimmed room to /device');
    const put = callsFor('/device', 'PUT')[0];
    check(put && put.headers && put.headers['X-LibreEcho-CSRF'] !== undefined, 'the room PUT carries the CSRF header');
    for (const bad of ['x'.repeat(49), 'Hall\nNext', 'Say "hi"', 'a\\b', 'é'.repeat(25)]) {
        resetCalls();
        $app('#room').value = bad;
        await $app('#save-room').onclick(); clearTimers();
        checkEqual(callsFor('/device', 'PUT').length, 0, `an invalid room is refused before any request (${JSON.stringify(bad).slice(0, 20)})`);
        has($app('#toast').textContent, 'at most 48', 'the refusal says why');
    }
    resetCalls();
    $app('#room').value = '';
    await $app('#save-room').onclick(); clearTimers();
    checkEqual(JSON.stringify(lastBody('/device', 'PUT')), JSON.stringify({ room: '' }), 'an empty room clears it');
}

/* #121: the news card says what turning it on fetches, escapes feed text and
   only links to the project's own HTTPS sites. */
async function caseNewsCard() {
    let html = newsHtml({ enabled: false, state: 'disabled', items: [] });
    checkEqual(html, '', 'news off shows no panel on the Overview');
    has(newsSettingsPanel({ enabled: false, state: 'disabled' }), 'nothing about this device is sent', 'the System switch explains what is fetched');
    has(newsSettingsPanel({ enabled: true, state: 'fresh' }), 'id="news-enabled" type="checkbox" checked', 'the System switch shows news on');
    const items = [
        { id: 'a', type: 'release', date: '2026-10-16', title: '0.14 <img src=x>', summary: 'S', url: 'https://github.com/aslater3/LibreEcho/releases' },
        { id: 'b', type: 'security', date: '2026-10-15', title: 'Bad link', summary: '', url: 'https://evil.example/x' },
        { id: 'c', type: 'progress', date: '2026-10-14', title: 'C', summary: '', url: 'https://libreecho.org/c' },
        { id: 'd', type: 'progress', date: '2026-10-13', title: 'Fourth', summary: '', url: 'https://libreecho.org/d' }
    ];
    html = newsHtml({ enabled: true, state: 'stale', last_success_epoch: 1760000000, items });
    check(!html.includes('<img src=x>'), 'feed titles are escaped');
    has(html, 'href="https://github.com/aslater3/LibreEcho/releases"', 'project links are kept');
    check(!html.includes('evil.example'), 'links to other hosts are dropped');
    has(html, 'Bad link', 'an item with a dropped link still shows as text');
    has(html, "couldn't refresh", 'stale news says so quietly');
    check(!html.includes('Fourth'), 'only the newest three show by default');
    has(html, 'id="news-more"', 'Show all is offered when there are more');
    check(newsHtml({ enabled: true, state: 'fresh', items }, true).includes('Fourth'), 'Show all shows every item');
    has(newsHtml(null), 'News unavailable', 'a failed news request shows a quiet note');
}

async function caseNurserySounds() {
    /* Issue LibreEcho-Platform#253: sleep sounds moved off the Audio page onto Nursery. */
    resetDom(); resetCalls();
    state.page = 'Audio'; state.renderGeneration++;
    await audioPage(); clearTimers();
    check(!content.innerHTML.includes('id="noise-colour"'), 'Audio page no longer carries the sleep-sounds panel');

    resetDom(); resetCalls();
    state.page = 'Nursery'; state.renderGeneration++;
    await nurseryPage(); clearTimers();
    const html = content.innerHTML;
    has(html, 'Sleep sounds', 'Nursery page renders the sleep-sounds panel');
    has(html, 'Heart rate (beats per minute', 'heartbeat tempo is labelled as a heart rate');
    has(html, 'Background whoosh', 'the bed is labelled as a background whoosh');
    check(!/\bBed\b/.test(html), 'the unexplained "Bed" label is gone');
    has(html, 'Your master volume is not changed', 'the level copy states the master volume is untouched');
    has(html, 'id="noise-heartbeat-options" hidden', 'heartbeat-only options are hidden for a noise source');
    has(html, 'id="noise-fade"', 'sleep-sounds panel offers a fade field');
    {
        /* A stray </div> once closed the page grid early and pushed the
           panels after it out of the layout. */
        state.page = 'Nursery'; state.renderGeneration++;
        routes['/baby-monitor'] = { sources: [{ id: '0:24', name: 'Array', card: 0, device: 24, microphones: [{ channel: 0, name: 'Mic 1' }] }], calibration: { complete: false } };
        await nurseryPage(); clearTimers();
        const full = content.innerHTML;
        delete routes['/baby-monitor'];
        checkEqual((full.match(/<div\b/g) || []).length, (full.match(/<\/div>/g) || []).length,
            'Nursery markup has balanced <div> tags with a microphone source present');
        check(full.includes('Microphone source') && full.includes('Listen in') && full.includes('Sleep sounds'), 'all three Nursery panels render with a source present');
        state.page = 'Nursery'; state.renderGeneration++;
        await nurseryPage(); clearTimers();
    }
    has(html, '<option value="heartbeat"', 'heartbeat source is selectable');

    $app('#noise-colour').value = 'heartbeat';
    $app('#noise-colour').onchange();
    checkEqual($app('#noise-heartbeat-options').hidden, false, 'choosing Heartbeat reveals heart rate and background');
    $app('#noise-bed').value = 'brown';
    $app('#noise-level').value = '30';
    $app('#noise-minutes').value = '60';
    $app('#noise-tempo').value = '72';
    $app('#noise-fade').value = '120';
    const monitorReads = callsFor('/baby-monitor', 'GET').length;
    await $app('#noise-start').onclick();
    clearTimers();
    const body = lastBody('/audio/noise', 'POST');
    checkEqual(JSON.stringify(body),
        JSON.stringify({ colour: 'heartbeat', source: 'heartbeat', bed: 'brown', level: 30, minutes: 60, fade_seconds: 120, tempo: 72 }),
        'starting a heartbeat POSTs source/bed/tempo/fade/timer/level');
    checkEqual(callsFor('/baby-monitor', 'GET').length, monitorReads,
        'starting a sleep sound refreshes its panel only, so a live monitor stream keeps its controls');

    /* A plain noise sends no heart rate and no background, whatever the hidden fields hold. */
    resetCalls();
    $app('#noise-colour').value = 'pink';
    $app('#noise-tempo').value = '5';
    await $app('#noise-start').onclick();
    clearTimers();
    const plain = lastBody('/audio/noise', 'POST');
    check(plain && plain.bed === 'none' && !('tempo' in plain), 'a noise source omits tempo and sends no background');

    /* A fade longer than the timer is rejected before any request. */
    resetCalls();
    $app('#noise-minutes').value = '15';
    $app('#noise-fade').value = '3000';
    await $app('#noise-start').onclick();
    clearTimers();
    checkEqual(callsFor('/audio/noise', 'POST').length, 0, 'a fade longer than the timer is rejected client-side');

    checkEqual(typeof $app('#noise-stop').onclick, 'function', 'the Stop control is bound to a handler');
    checkEqual(state.busy, false, 'the page is not busy before Stop');
    await $app('#noise-stop').onclick();
    clearTimers();
    checkEqual(callsFor('/audio/noise', 'DELETE').length, 1, 'Stop DELETEs the sleep-sounds endpoint');
    check(callsFor('/audio/noise', 'DELETE')[0].headers['X-LibreEcho-CSRF'] !== undefined, 'Stop carries the CSRF header');
}

async function caseNurseryLegacyRoute() {
    const replaced = [];
    const saved = { loc: globalThis.location, hist: globalThis.history };
    globalThis.location = { pathname: '/baby-monitor', hash: '', host: 'fake-device' };
    globalThis.history = { pushState() {}, replaceState(_s, _t, url) { replaced.push(url); } };
    try {
        checkEqual(pageFromLocation(), 'Nursery', 'the old /baby-monitor address opens the Nursery page');
        checkEqual(replaced[0], '/nursery', 'the old address is rewritten to /nursery');
        checkEqual(navItems().some(([n]) => n === 'Baby Monitor'), false, 'the menu no longer lists Baby Monitor');
    } finally { globalThis.location = saved.loc; globalThis.history = saved.hist; }
}

async function caseUsbCapabilityGate() {
    const OTA = { supported: true, current_slot: 'a', inactive_slot: 'b', state: 'idle', progress: 0, channel: 'stable', latest_version: '0.14.0', automatic_updates: false, rollback_available: false, source_reachable: 'true' };
    routes['/system/update'] = OTA;
    /* Opus advertised: .opus gets a Play button, .mp3 too. */
    resetDom(); resetCalls();
    routes['/storage/usb'] = Object.assign({}, USB, { playable_formats: ['mp3', 'opus', 'ogg'] });
    state.data.status = { simulated: true };
    state.page = 'System'; state.renderGeneration++;
    $app('#feature-usb-host').checked = true;
    await systemPage(); await settle(5); clearTimers();
    $app('#feature-usb-host').checked = true;
    state.features = { usb_host: true };
    await systemPage(); await settle(5); clearTimers();
    has($app('#usb-storage').innerHTML, 'clip.opus', 'USB listing shows the opus file');
    check(/clip\.opus[\s\S]{0,80}Play/.test($app('#usb-storage').innerHTML),
        'with Opus advertised, a .opus file offers Play');
    has($app('#usb-storage').innerHTML, 'MP3, OPUS', 'the playable-formats line advertises MP3 and OPUS');
    /* Ogg Opus is commonly named .ogg; radiod sniffs the container, so the
       UI must offer Play for it exactly like .opus (Codex review on 1f28b6c). */
    check(/tune\.ogg[\s\S]{0,80}Play/.test($app('#usb-storage').innerHTML),
        'with Opus advertised, a .ogg file offers Play');

    /* Opus absent: .opus is listed but not playable; .mp3 still plays. */
    resetDom(); resetCalls();
    routes['/storage/usb'] = Object.assign({}, USB, { playable_formats: ['mp3'] });
    state.page = 'System'; state.renderGeneration++;
    $app('#feature-usb-host').checked = true;
    state.features = { usb_host: true };
    await systemPage(); await settle(5); clearTimers();
    const gate = $app('#usb-storage').innerHTML;
    check(/song\.mp3[\s\S]{0,80}Play/.test(gate), 'mp3 still offers Play without an Opus decoder');
    check(!/clip\.opus[\s\S]{0,80}Play/.test(gate), 'without Opus advertised, .opus offers no Play');
    has(gate, 'Opus decode is not available on this image', 'the .opus file explains why it is not playable');
    check(!/tune\.ogg[\s\S]{0,80}Play/.test(gate), 'without Opus advertised, .ogg offers no Play');
    check(/tune\.ogg[\s\S]{0,160}Opus decode is not available/.test(gate),
        'the .ogg file explains the missing Opus decoder');
    has(gate, 'MP3', 'the playable-formats line reports MP3');

    /* Missing capability defaults to mp3-only (never optimistically opus). */
    resetDom(); resetCalls();
    routes['/storage/usb'] = Object.assign({}, USB);
    delete routes['/storage/usb'].playable_formats;
    state.page = 'System'; state.renderGeneration++;
    $app('#feature-usb-host').checked = true;
    state.features = { usb_host: true };
    await systemPage(); await settle(5); clearTimers();
    check(!/clip\.opus[\s\S]{0,80}Play/.test($app('#usb-storage').innerHTML),
        'a missing capability is treated as mp3-only, never opus');
}

function voiceTurns() {
    return [
        { id: 6, at_ms: 6000, status: 'complete', preview: 'sixth' },
        { id: 12, at_ms: 12000, status: 'complete', preview: 'twelfth' },
        { id: 3, at_ms: 3000, status: 'complete', preview: 'third' },
        { id: 11, at_ms: 11000, status: 'error', preview: 'eleventh' },
        { id: 1, at_ms: 1000, status: 'complete', preview: 'first' },
        { id: 10, at_ms: 10000, status: 'complete', preview: 'tenth' },
        { id: 2, at_ms: 2000, status: 'complete', preview: 'second' },
        { id: 9, at_ms: 9000, status: 'complete', preview: 'ninth' },
        { id: 4, at_ms: 4000, status: 'complete', preview: 'fourth' },
        { id: 8, at_ms: 8000, status: 'complete', preview: 'eighth' },
        { id: 5, at_ms: 5000, status: 'complete', preview: 'fifth' },
        { id: 7, at_ms: 7000, status: 'complete', preview: 'seventh' }
    ];
}

async function caseRecentVoiceCollection() {
    resetDom(); resetCalls();
    $app('#voice-history').innerHTML = '';
    routes['/assistant/history'] = { history_generation: 4, capacity: 10, turns: voiceTurns() };
    bindVoiceHistory();
    await settle(8);
    const html = $app('#voice-history').innerHTML;
    const order = [...html.matchAll(/class="voice-turn" role="listitem" data-id="(\d+)"/g)].map(m => Number(m[1]));
    checkEqual(order.length, 10, 'the recent-voice ring is capped at 10 rows');
    checkEqual(order[0], 12, 'recent voice is newest-first');
    checkEqual(order[1], 11, 'newest-first ordering continues');
    check(html.indexOf('twelfth') < html.indexOf('sixth'), 'the newest preview precedes older previews');
    check(!/role="listitem" data-id="1"/.test(html), 'older turns beyond the cap are omitted');
    has(html, 'error', 'a failed turn renders its error status');
}

/* Canonical schema. voice_history.c serializes each turn's moment as an ISO
   8601 `timestamp` with a numeric offset (e.g. 2026-09-30T21:00:12+00:00), not
   the pre-0.14 latency `at_ms`. The panel must render that time, order by it,
   and never print "—" for a valid canonical record; a missing or unparseable
   value must still degrade to "—" rather than "Invalid Date"/NaN. */
function canonicalStamp(id) {
    return new Date(Date.UTC(2026, 8, 30, 21, 0, id)).toISOString().replace(/\.000Z$/, '+00:00');
}
function canonicalVoiceTurns() {
    return voiceTurns().map(t => ({
        id: t.id, timestamp: canonicalStamp(t.id), status: t.status,
        transcript_preview: t.preview, response_preview: '',
        transcript_truncated: false, response_truncated: false,
        transcript_length: 0, response_length: 0, stt_ms: 0, assistant_ms: 0, tts_ms: 0, error: null
    }));
}

async function caseRecentVoiceCanonicalTimestamp() {
    resetDom(); resetCalls();
    routes['/assistant/history'] = { history_generation: 7, capacity: 10, count: 12, preview_chars: 64, turns: canonicalVoiceTurns() };
    bindVoiceHistory();
    await settle(8);
    const html = $app('#voice-history').innerHTML;
    const order = [...html.matchAll(/class="voice-turn" role="listitem" data-id="(\d+)"/g)].map(m => Number(m[1]));
    checkEqual(order.length, 10, 'the canonical ring is capped at 10 rows');
    checkEqual(order[0], 12, 'canonical turns are ordered newest-first by their ISO timestamp');
    checkEqual(order[1], 11, 'canonical newest-first ordering continues');
    const times = [...html.matchAll(/<time>([^<]*)<\/time>/g)].map(m => m[1]);
    checkEqual(times.length, 10, 'every canonical row renders a <time>');
    check(times.every(v => v && v !== '—'), 'no canonical row shows a placeholder dash for a valid timestamp');
    checkEqual(times[0], new Date(canonicalStamp(12)).toLocaleTimeString(), 'the newest canonical row renders its ISO timestamp');
    /* transcript_preview (not the legacy `preview`) is the canonical text field. */
    has(html, 'twelfth', 'the canonical transcript_preview is rendered');
    check(!/—/.test(html), 'no placeholder dash leaks into the canonical list');

    /* Safe fallback: missing, empty or unparseable times degrade to "—". */
    checkEqual(voiceTurnTime({}), '—', 'a turn with no time field falls back to a dash');
    checkEqual(voiceTurnTime({ timestamp: '' }), '—', 'an empty timestamp falls back to a dash');
    checkEqual(voiceTurnTime({ timestamp: 'not-a-date' }), '—', 'an unparseable timestamp falls back to a dash');
    checkEqual(voiceTurnTime({ timestamp: '1970-01-01T00:00:00+00:00' }), '—', 'the device epoch fallback stamp still reads as unknown');

    /* Legacy at_ms/at is preserved for the pre-0.14 shape. */
    checkEqual(voiceTurnTime({ at_ms: 9000 }), new Date(9000).toLocaleTimeString(), 'legacy at_ms still renders its time');
    checkEqual(voiceTurnTime({ at: 12000 }), new Date(12000).toLocaleTimeString(), 'legacy at still renders its time');
    checkEqual(voiceTurnTime({ at_ms: 9000, timestamp: canonicalStamp(12) }), new Date(canonicalStamp(12)).toLocaleTimeString(),
        'the canonical timestamp wins over a stale legacy at_ms');
}

async function caseRecentVoiceLegacyOrderingPreserved() {
    resetDom(); resetCalls();
    routes['/assistant/history'] = { history_generation: 4, turns: voiceTurns() };
    bindVoiceHistory();
    await settle(8);
    const html = $app('#voice-history').innerHTML;
    const order = [...html.matchAll(/class="voice-turn" role="listitem" data-id="(\d+)"/g)].map(m => Number(m[1]));
    checkEqual(order[0], 12, 'legacy at_ms fixtures still order newest-first');
    check(!/—/.test(html), 'legacy at_ms fixtures still render a time, not a dash');
}

/* Regression (Codex review on d650caf): the row status pill used a
   `not error|fail -> success` test, so a timed_out or cancelled turn rendered
   green. Only the canonical `completed` status may read as success; timed_out
   (and the stt/tts failures) are failures and a cancelled turn is neutral. */
async function caseRecentVoiceStatusClasses() {
    resetDom(); resetCalls();
    routes['/assistant/history'] = { history_generation: 9, capacity: 10, turns: [
        { id: 5, timestamp: canonicalStamp(5), status: 'completed', transcript_preview: 'done' },
        { id: 4, timestamp: canonicalStamp(4), status: 'timed_out', transcript_preview: 'late' },
        { id: 3, timestamp: canonicalStamp(3), status: 'cancelled', transcript_preview: 'stopped' },
        { id: 2, timestamp: canonicalStamp(2), status: 'stt_failed', transcript_preview: '' },
        { id: 1, timestamp: canonicalStamp(1), status: 'tts_failed', transcript_preview: 'heard' }
    ] };
    bindVoiceHistory();
    await settle(8);
    const html = $app('#voice-history').innerHTML;
    check(/<span class="status ok">completed<\/span>/.test(html), 'a completed turn is styled success');
    check(/<span class="status error">timed_out<\/span>/.test(html), 'a timed_out turn is styled as a failure');
    check(/<span class="status neutral">cancelled<\/span>/.test(html), 'a cancelled turn is neutral, never success');
    check(/<span class="status error">stt_failed<\/span>/.test(html), 'an stt_failed turn is styled as a failure');
    check(/<span class="status error">tts_failed<\/span>/.test(html), 'a tts_failed turn is styled as a failure');
    check(!/class="status ok">(timed_out|cancelled|stt_failed|tts_failed)/.test(html), 'no non-completed status is ever styled success');
}

async function caseRecentVoiceDetailEscaped() {
    resetDom();
    const body = makeElement('detail-body'); body.innerHTML = ''; body.hidden = true;
    const box = makeElement('turn'); box.querySelector = sel => sel === '.voice-detail-body' ? body : null;
    const btn = makeElement('detail'); btn.closest = () => box; btn.dataset = { id: '11' };
    routes['/assistant/history/11'] = { id: 11, transcript: '<b>hello</b>', response: 'hi & bye', status: 'complete' };
    await voiceHistoryDetail('11', btn);
    has(body.innerHTML, '&lt;b&gt;hello&lt;/b&gt;', 'the transcript is escaped when opened');
    has(body.innerHTML, 'hi &amp; bye', 'the response is escaped when opened');
    checkEqual(callsFor('/assistant/history/11').length, 1, 'opening a turn fetches its detail endpoint');
}

async function caseRecentVoiceStaleDetail() {
    resetDom();
    const body = makeElement('detail-body'); body.hidden = true; body.isConnected = true;
    const box = makeElement('turn'); box.querySelector = () => body;
    const btn = makeElement('detail'); btn.closest = () => box; btn.dataset = { id: '5' };
    let release;
    routes['/assistant/history/5'] = () => new Promise(resolve => { release = resolve; });
    const pending = voiceHistoryDetail('5', btn);
    await settle();
    /* Clearing bumps the generation: the in-flight detail must not paint. */
    await voiceHistoryClear();
    release({ id: 5, transcript: 'stale transcript', response: 'stale', status: 'complete' });
    await pending;
    check(!body.innerHTML.includes('stale transcript'), 'a detail response superseded by clear does not overwrite the list');
}

/* Regression (Codex review on bcfef3e): the shared api() helper only attached
 * the CSRF header when a body was present, so the bodyless DELETE the Recent
 * voice Clear button sends was refused with 403 and history was never cleared.
 * Assert on the fetch options the shipped helper actually built. */
async function caseVoiceClearSendsCsrf() {
    resetDom(); resetCalls();
    state.csrf = 'csrf-token';
    routes['/assistant/history'] = { turns: [], history_generation: 2 };
    await voiceHistoryClear();
    const del = callsFor('/assistant/history', 'DELETE');
    checkEqual(del.length, 1, 'Clear issues a DELETE for the voice history');
    checkEqual(del[0].headers['X-LibreEcho-CSRF'], 'csrf-token',
        'the bodyless DELETE carries the CSRF header');
    check(!('Content-Type' in del[0].headers), 'a bodyless DELETE sends no Content-Type');
    resetCalls();
    await voiceHistoryLoad();
    const get = callsFor('/assistant/history', 'GET');
    checkEqual(get.length, 1, 'Refresh GETs the voice history');
    check(!('X-LibreEcho-CSRF' in get[0].headers), 'a GET is not sent a CSRF header');
    delete routes['/assistant/history'];
}

async function caseRecentVoiceLoadRace() {
    resetDom(); resetCalls();
    const box = $app('#voice-history');
    let release;
    routes['/assistant/history'] = () => new Promise(resolve => { release = resolve; });
    const first = voiceHistoryLoad();
    await settle();
    routes['/assistant/history'] = { history_generation: 9, turns: [{ id: 99, at_ms: 9000, status: 'complete', preview: 'fresh' }] };
    const second = voiceHistoryLoad();
    await settle(8);
    check(box.innerHTML.includes('fresh'), 'the newer collection renders');
    release({ history_generation: 8, turns: [{ id: 1, at_ms: 1000, status: 'complete', preview: 'stale-old' }] });
    await first; await second;
    check(!box.innerHTML.includes('stale-old'), 'a stale collection response cannot overwrite the newer list');
}

async function caseSimulationLatencyAlias() {
    resetDom(); resetCalls();
    routes['/assistant/latency'] = { history_generation: 5, turns: [{ at_ms: 1000, first_pcm_ms: 250 }] };
    localStorage.removeItem('libreecho-simulation-device-history');
    await simHistoryLoad();
    checkEqual(callsFor('/assistant/latency').length, 1, 'the Simulation history reads the new latency alias');
    checkEqual(callsFor('/assistant/history', 'GET').length, 0, 'the Simulation history no longer reads the voice collection');
}

async function caseNetworkRecovery() {
    resetDom(); resetCalls();
    state.page = 'Network'; state.renderGeneration++;
    await networkPage(); clearTimers();
    const html = content.innerHTML;
    has(html, 'Recovery access point', 'Network page renders the recovery panel');
    has(html, 'Automatic fallback', 'recovery panel shows the automatic-fallback setting');
    has(html, 'LibreEcho-Setup-1234', 'recovery panel shows the recovery SSID');
    has(html, 'opt-in', 'the automatic fallback is described as opt-in');
    checkEqual($app('#recovery-auto').checked, false, 'automatic fallback defaults off');
    has(html, 'briefly disconnects', 'the panel explains the AP to STA handover disconnect');

    $app('#recovery-enabled').checked = true;
    $app('#recovery-auto').checked = true;
    $app('#recovery-timeout').value = '300';
    await $app('#save-recovery').onclick();
    clearTimers();
    checkEqual(JSON.stringify(lastBody('/network/recovery', 'PUT')),
        JSON.stringify({ enabled: true, auto_enabled: true, timeout_seconds: 300 }),
        'saving recovery PUTs enabled/auto_enabled/timeout_seconds');

    resetCalls();
    $app('#recovery-timeout').value = '5';
    await $app('#save-recovery').onclick();
    clearTimers();
    checkEqual(callsFor('/network/recovery', 'PUT').length, 0, 'an out-of-range recovery timeout is rejected');
}

async function caseRecoverySecret() {
    resetDom(); resetCalls();
    state.page = 'Network'; state.renderGeneration++;
    await networkPage(); clearTimers();
    const before = JSON.stringify([...localStorage._map.entries()]) + JSON.stringify([...sessionStorage._map.entries()]);
    routes['/network/recovery/prepare'] = { ssid: 'LibreEcho-Setup-1234', psk: 'abc<X>def' };
    await $app('#recovery-prepare').onclick();
    const box = $app('#recovery-secret');
    checkEqual(box.hidden, false, 'preparing reveals the secret region');
    has(box.innerHTML, 'LibreEcho-Setup-1234', 'the prepared SSID is shown');
    has(box.innerHTML, 'abc&lt;X&gt;def', 'the recovery password is escaped when shown');
    has(box.innerHTML, 'shown only once', 'the secret warns that it is shown only once');
    checkEqual(callsFor('/network/recovery/prepare', 'POST').length, 1, 'Prepare POSTs the recovery prepare endpoint');
    const after = JSON.stringify([...localStorage._map.entries()]) + JSON.stringify([...sessionStorage._map.entries()]);
    checkEqual(after, before, 'the recovery password is never written to browser storage');
    check(!after.includes('abc<X>def') && !after.includes('abc&lt;X&gt;def'), 'the recovery password never reaches storage');

    await $app('#recovery-stop').onclick();
    clearTimers();
    checkEqual(callsFor('/network/recovery/stop', 'POST').length, 1, 'Stop POSTs the recovery stop endpoint');
}

/* ------------------------------------------- 0.14 save-wiring / mode regressions */

async function caseSaveControlsBindDirty() {
    /* ledBasePanels and recoveryPanel render their Save buttons disabled, so
       bindLedBase/bindRecovery must wire each control through bindDirty or the
       button can never become usable. This is the wiring defect the real
       browser suite catches by clicking; here the wiring itself is asserted. */
    resetDom(); resetCalls();
    const real = vm.runInThisContext('bindDirty');
    const wired = [];
    globalThis.bindDirty = (ids, button) => { wired.push({ ids: [...ids], button }); return real(ids, button); };
    try {
        state.page = 'LED & Buttons'; state.renderGeneration++;
        await ledPage(); clearTimers();
        check(wired.some(w => w.button === '#save-led-idle' && w.ids.includes('#led-idle-mode')),
            'the idle-behaviour Save button is wired through bindDirty');
        check(wired.some(w => w.button === '#save-led-sleep' &&
            ['#led-sleep-mode', '#led-sleep-brightness', '#led-sleep-period', '#led-sleep-timer', '#led-sleep-restore'].every(id => w.ids.includes(id))),
            'the sleep-light Save button is wired through bindDirty for all five controls');

        resetDom(); resetCalls(); wired.length = 0;
        state.page = 'Network'; state.renderGeneration++;
        await networkPage(); clearTimers();
        check(wired.some(w => w.button === '#save-recovery' &&
            ['#recovery-enabled', '#recovery-auto', '#recovery-timeout'].every(id => w.ids.includes(id))),
            'the recovery settings Save button is wired through bindDirty');
    } finally {
        globalThis.bindDirty = real;
    }
}

async function caseRecoveryModeDisplay() {
    const base = Object.assign({}, NETWORK.recovery);
    const htmlFor = mode => recoveryPanel({ recovery: Object.assign({}, base, { mode }) });
    const active = htmlFor('recovery-ap');
    check(/data-recovery-mode="recovery-ap"/.test(active) && /status-dot ok/.test(active),
        'recovery-ap is the only mode shown as an active (ok) access point');
    check(active.includes('Recovery access point is active'), 'recovery-ap shows its serving label');
    for (const mode of ['client', 'armed', 'stopped', 'stopping', 'unavailable']) {
        const html = htmlFor(mode);
        check(/status-dot warn/.test(html) && !/status-dot ok/.test(html),
            `${mode} is not shown as an active recovery access point`);
    }
    const handover = htmlFor('handover');
    check(handover.includes('Handover') && /status-dot warn/.test(handover),
        'handover gets its own label and is not shown as an active access point');
}

/* ---------------------------------------------------------- setup.js (captive) */

function setupSandbox(config, search = '', options = {}) {
    const store = {};
    if (options.token) store['libreecho-token'] = options.token;
    const unauthorized = new Set(options.unauthorized || []);
    const setupCalls = [];
    function classes() { const s = new Set(); return { add: c => s.add(c), remove: c => s.delete(c), toggle: (c, on) => on ? s.add(c) : s.delete(c), contains: c => s.has(c), _set: s }; }
    function el(id) { return { id, innerHTML: '', textContent: '', value: '', checked: false, disabled: false, hidden: id === 'recovery-login' || id === 'recovery-network', type: '', classList: classes(), dataset: {}, style: {}, scrollIntoView() {}, addEventListener() {}, focus() {}, onclick: null, onchange: null, oninput: null }; }
    const map = new Map();
    const step0 = el('step0'); step0.dataset = { step: '0' };
    const step1 = el('step1'); step1.dataset = { step: '1' };
    const pages = [step0, step1, el('recovery-login'), el('recovery-network')];
    pages.forEach(p => map.set(p.id, p));
    const document = {
        querySelector(s) { const id = s.slice(1); if (!map.has(id)) map.set(id, el(id)); return map.get(id); },
        querySelectorAll(s) {
            if (s === '.setup-page') return pages;
            if (s === '.wifi-option') return [];
            return [];
        },
        createElement: el, body: el('body'), addEventListener() {}
    };
    const sessionStorage = { getItem: k => (k in store ? store[k] : null), setItem: (k, v) => { store[k] = String(v); }, removeItem: k => { delete store[k]; } };
    const sandbox = {
        document, sessionStorage, location: { replaced: [], replace(u) { this.replaced.push(u); }, href: '/', search, hash: '' }, history: {},
        console, setTimeout: (fn) => setTimeout(fn, 0), clearTimeout, Promise, JSON, Math, Number, String, Array, Object, Date, RegExp, Error, isNaN,
        confirm: () => true,
        fetch: async (url, opts = {}) => {
            const p = String(url).replace('/api/v1', '');
            setupCalls.push({ path: p, method: opts.method || 'GET', body: opts.body ? JSON.parse(opts.body) : null });
            if (unauthorized.has(p)) return { ok: false, status: 401, json: async () => ({ ok: false, data: null, error: { code: 'auth_required', message: 'Authentication is required' } }) };
            let data = {};
            if (p === '/config') data = Object.assign({ csrf_token: 'csrf-x', os_version: '0.14.0' }, config);
            else if (p === '/network/wifi/scan') data = { networks: [{ ssid: 'HomeNet', security: 'wpa2', signal: 80, capabilities: 'WPA2' }] };
            else if (p === '/auth') data = { authenticated: true, username: 'owner' };
            else if (p === '/auth/login') data = { token: 'tok-recovery', username: 'owner' };
            return { ok: true, status: 200, json: async () => ({ ok: true, data }) };
        }
    };
    sandbox.window = sandbox; sandbox.globalThis = sandbox;
    vm.createContext(sandbox);
    return { sandbox, setupCalls, map, store };
}
async function runSetup(config, search, options) {
    const ctx = setupSandbox(config, search || '', options || {});
    vm.runInContext(fs.readFileSync(path.join(ROOT, 'web/js/setup.js'), 'utf8'), ctx.sandbox, { filename: 'setup.js' });
    await settle(8);
    return ctx;
}

async function caseCaptiveRecoveryConfigured() {
    const ctx = await runSetup({ bootstrap_required: false, authentication: 'users' }, '?recovery=1');
    const setupCalls = ctx.setupCalls;
    const q = sel => ctx.sandbox.document.querySelector(sel);
    checkEqual(q('#recovery-login').hidden, false, 'a configured device shows the recovery sign-in page');
    checkEqual(q('#recovery-network').hidden, true, 'the Wi-Fi page is hidden until signed in');
    checkEqual(q('#setup-actions').hidden, true, 'the wizard footer is hidden in recovery');
    checkEqual(setupCalls.filter(c => c.path === '/auth/bootstrap').length, 0, 'the recovery path never calls account creation');
    checkEqual(q('#step0').classList.contains('active'), false, 'the one-time account step is never activated');
    checkEqual(setupCalls.filter(c => c.path === '/setup').length, 0, 'the recovery path does not run the setup wizard');

    /* Sign in, then the Wi-Fi-only page appears. */
    q('#recovery-username').value = 'owner';
    q('#recovery-password').value = 'correct horse';
    await q('#recovery-signin').onclick();
    checkEqual(setupCalls.filter(c => c.path === '/auth/login').length, 1, 'sign-in POSTs to the login endpoint');
    checkEqual(q('#recovery-login').hidden, true, 'the sign-in page is hidden after signing in');
    checkEqual(q('#recovery-network').hidden, false, 'the Wi-Fi-only recovery page is shown after signing in');
    checkEqual(setupCalls.filter(c => c.path === '/auth/bootstrap').length, 0, 'no account is created on sign-in');

    q('#recovery-ssid').value = 'HomeNet';
    q('#recovery-security').value = 'wpa2';
    q('#recovery-wifi-password').value = 'super-secret';
    await q('#recovery-connect').onclick();
    const connect = setupCalls.filter(c => c.path === '/network/wifi/connect');
    checkEqual(connect.length, 1, 'recovery connect POSTs the Wi-Fi credentials');
    checkEqual(JSON.stringify(connect[0].body), JSON.stringify({ ssid: 'HomeNet', password: 'super-secret', security: 'wpa2' }), 'the connect body carries the chosen network');
    has(q('#recovery-status').textContent, 'disconnect', 'the page warns the phone will disconnect during the handover');
}

async function caseFirstBootWizardUnchanged() {
    const ctx = await runSetup({ bootstrap_required: true, authentication: 'bootstrap-required' });
    const q = sel => ctx.sandbox.document.querySelector(sel);
    checkEqual(q('#step0').classList.contains('active'), true, 'an unconfigured device still starts the first-boot wizard');
    checkEqual(q('#recovery-login').hidden, true, 'the recovery sign-in is not shown on first boot');
    checkEqual(ctx.setupCalls.filter(c => c.path === '/auth/login').length, 0, 'first boot does not try to sign in');
}

async function caseConfiguredPlainVisitRedirectsToLogin() {
    const ctx = await runSetup({ bootstrap_required: false, authentication: 'users' });
    const q = sel => ctx.sandbox.document.querySelector(sel);
    checkEqual(ctx.sandbox.location.replaced.includes('/login'), true, 'a plain configured visit still routes to the login page');
    checkEqual(q('#recovery-login').hidden, true, 'the recovery sign-in is not shown without the recovery hint');
    checkEqual(ctx.setupCalls.filter(c => c.path === '/auth/bootstrap').length, 0, 'a configured device never recreates the account');
    checkEqual(ctx.setupCalls.filter(c => c.path === '/setup').length, 0, 'a configured device is not sent through the setup wizard');
}

/* Regression (Codex review on 5660cc2): the captive recovery flow trusted any
 * sessionStorage token by truthiness, so an expired/revoked session skipped
 * sign-in and the owner landed on a Wi-Fi page whose requests all 401'd. The
 * stored token is now validated against /api/v1/auth, and any 401 from the
 * recovery scan or connect returns to sign-in with the token cleared. */

async function caseRecoveryExpiredSessionShowsSignin() {
    const ctx = await runSetup({ bootstrap_required: false, authentication: 'users' }, '?recovery=1',
        { token: 'expired-token', unauthorized: ['/auth'] });
    const q = sel => ctx.sandbox.document.querySelector(sel);
    checkEqual(ctx.setupCalls.filter(c => c.path === '/auth').length, 1, 'the stored recovery token is validated against the auth endpoint');
    checkEqual(q('#recovery-login').hidden, false, 'an expired recovery session shows the sign-in page');
    checkEqual(q('#recovery-network').hidden, true, 'the Wi-Fi page is hidden for an expired session');
    check(!('libreecho-token' in ctx.store), 'the expired token is cleared from sessionStorage');
    checkEqual(ctx.setupCalls.filter(c => c.path === '/network/wifi/scan').length, 0, 'the Wi-Fi page is not reached with an expired session');
    checkEqual(ctx.setupCalls.filter(c => c.path === '/auth/bootstrap').length, 0, 'no account is created for an expired session');
}

async function caseRecoveryScanUnauthorizedReturnsToSignin() {
    const ctx = await runSetup({ bootstrap_required: false, authentication: 'users' }, '?recovery=1',
        { token: 'live-token', unauthorized: ['/network/wifi/scan'] });
    const q = sel => ctx.sandbox.document.querySelector(sel);
    checkEqual(ctx.setupCalls.filter(c => c.path === '/auth').length, 1, 'a live token is validated before the Wi-Fi page');
    checkEqual(ctx.setupCalls.filter(c => c.path === '/network/wifi/scan').length, 1, 'the recovery scan is attempted for a live session');
    checkEqual(q('#recovery-login').hidden, false, 'a 401 from the recovery scan returns to sign-in');
    checkEqual(q('#recovery-network').hidden, true, 'the Wi-Fi page is hidden after a scan 401');
    check(!('libreecho-token' in ctx.store), 'the rejected token is cleared after a scan 401');
}

async function caseRecoveryConnectUnauthorizedReturnsToSignin() {
    const ctx = await runSetup({ bootstrap_required: false, authentication: 'users' }, '?recovery=1',
        { token: 'live-token', unauthorized: ['/network/wifi/connect'] });
    const q = sel => ctx.sandbox.document.querySelector(sel);
    checkEqual(q('#recovery-network').hidden, false, 'a live session reaches the Wi-Fi page');
    q('#recovery-ssid').value = 'HomeNet';
    q('#recovery-security').value = 'wpa2';
    q('#recovery-wifi-password').value = 'super-secret';
    await q('#recovery-connect').onclick();
    checkEqual(ctx.setupCalls.filter(c => c.path === '/network/wifi/connect').length, 1, 'the connect is attempted for a live session');
    checkEqual(q('#recovery-login').hidden, false, 'a 401 from the recovery connect returns to sign-in');
    check(!('libreecho-token' in ctx.store), 'the rejected token is cleared after a connect 401');
}

/* ------------------------------------------------------------------- main */

async function main() {
    const watchdog = setTimeout(() => { console.error('feature batch UI: timed out'); process.exit(1); }, 30000);
    const cases = [
        ['LED idle/sleep controls and diagnostics', caseLedControls],
        ['action button sleep-sound toggle', caseActionButtonNoise],
        ['action button start listening, play/pause and long press', caseActionButtonLongPress],
        ['LED diagnostics escape untrusted text', caseLedDiagnosticsEscaped],
        ['SSH status note (#24)', caseSshStatusNote],
        ['recovery / reflash mode (#27)', caseRecoveryMode],
        ['appearance panel (#188)', caseAppearance],
        ['local services panel (#170)', caseLocalServices],
        ['device room field (#64)', caseDeviceRoom],
        ['news card (#121)', caseNewsCard],
        ['nursery sounds source/bed/tempo/fade/timer', caseNurserySounds],
        ['announcement voice follows the speaking engine (#63)', caseAnnouncementVoiceFollowsEngine],
        ['nursery legacy route', caseNurseryLegacyRoute],
        ['USB .opus gated by advertised capability', caseUsbCapabilityGate],
        ['recent voice newest-first cap of 10', caseRecentVoiceCollection],
        ['recent voice canonical ISO timestamp rendering', caseRecentVoiceCanonicalTimestamp],
        ['recent voice legacy at_ms ordering preserved', caseRecentVoiceLegacyOrderingPreserved],
        ['recent voice status classes are truthful', caseRecentVoiceStatusClasses],
        ['recent voice detail fetch and escaping', caseRecentVoiceDetailEscaped],
        ['recent voice stale detail after clear', caseRecentVoiceStaleDetail],
        ['recent voice Clear sends the CSRF header', caseVoiceClearSendsCsrf],
        ['recent voice stale collection race', caseRecentVoiceLoadRace],
        ['Simulation history uses the latency alias', caseSimulationLatencyAlias],
        ['network recovery save/validate', caseNetworkRecovery],
        ['network recovery owner-prepared secret', caseRecoverySecret],
        ['LED and recovery Save controls are wired through bindDirty', caseSaveControlsBindDirty],
        ['recovery panel reflects actual networkd modes', caseRecoveryModeDisplay],
        ['configured device captive recovery', caseCaptiveRecoveryConfigured],
        ['configured device plain visit redirects to login', caseConfiguredPlainVisitRedirectsToLogin],
        ['recovery expired session returns to sign-in', caseRecoveryExpiredSessionShowsSignin],
        ['recovery scan 401 returns to sign-in', caseRecoveryScanUnauthorizedReturnsToSignin],
        ['recovery connect 401 returns to sign-in', caseRecoveryConnectUnauthorizedReturnsToSignin],
        ['first-boot wizard unchanged', caseFirstBootWizardUnchanged]
    ];
    for (const [name, run] of cases) {
        console.log('case: ' + name);
        try { await run(); } catch (error) {
            failures.push(`${name}: ${error && error.stack ? error.stack : error}`);
            console.error('  FAIL: ' + name + ' threw: ' + (error && error.message ? error.message : error));
        }
    }
    clearTimeout(watchdog);
    clearTimers();
    if (failures.length) {
        console.error(`feature batch UI: ${failures.length} check(s) failed`);
        process.exit(1);
    }
    console.log('feature batch UI: ok');
    process.exit(0);
}
main();
