const RESTART = '/restart';
const OTA_UPLOAD = '/ota/';
const CONFIG_FILE_PATH = '/fs/config.json';
const LATEST_RELEASE = 'https://github.com/shmuelzon/esp32-ipcam/releases';
const STATUS = '/status';
const CAMERA_STATUS = '/camera/status';
const CAMERA_CONTROL = '/camera/control';
const CAMERA_REG = '/camera/reg';
const CAMERA_STILL = '/still';

const $ = id => document.getElementById(id);

/* Helpers */
function progress(show = true) {
    $('progress').hidden = !show;
    document.querySelectorAll('button').forEach(b => b.disabled = show);
}

let toastTimer;
function toaster(message) {
    const el = $('message');
    el.innerText = message;
    el.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.hidden = true, 3000);
}

function formatUptime(s) {
    const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60);
    return d ? `${d}d ${h}h` : h ? `${h}h ${m}m` : `${m}m`;
}

/* Management */
function restart(ask = false) {
    if (ask && !confirm('Restart the device?'))
        return;
    fetch(RESTART, { method: 'POST' })
        .then(() => window.open('/busy.html', '_self'))
        .catch(err => { toaster("Can't restart"); console.error(err); });
}

function getStatus() {
    fetch(STATUS, { cache: 'no-store' })
        .then(response => response.json())
        .then(json => {
            $('software-version').innerText = json.version;
            if (json.hostname) {
                $('hostname').innerText = json.hostname;
                document.title = json.hostname;
            }
            if (json.uptime !== undefined) $('chip-uptime').innerText = 'Up ' + formatUptime(json.uptime);
            if (json.rssi) $('chip-rssi').innerText = `WiFi ${json.rssi} dBm`;
            if (json.free_internal !== undefined)
                $('chip-memory').innerText =
                    `RAM ${(json.free_internal / 1024).toFixed(0)}K / ${(json.free_heap / 1048576).toFixed(1)}M`;
        })
        .catch(() => {});
}

function getLatestReleaseInfo() {
    fetch('https://api.github.com/repos/shmuelzon/esp32-ipcam/tags')
        .then(response => response.json())
        .then(json => {
            const release = json[0];
            if (release)
                $('latest-release-id').innerHTML =
                    `latest <a class="link" href="${LATEST_RELEASE}" target="_blank">${release.name}</a>`;
        })
        .catch(() => {});
}

function otaStartUpload(type) {
    const file = $(type + '-file').files[0];
    if (!file)
        return;
    progress(true);
    fetch(OTA_UPLOAD + type, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: file
    })
        .then(res => {
            if (!res.ok) throw new Error(res.statusText);
            toaster('Upload complete');
            window.open('/busy.html', '_self');
        })
        .catch(err => {
            progress(false);
            toaster(`Can't upload ${type}`);
            console.error(err);
        });
}

function openConfigEditor() {
    fetch(CONFIG_FILE_PATH, { cache: 'no-store' })
        .then(response => response.json())
        .then(json => {
            $('config-file').value = JSON.stringify(json, null, 2);
            $('dlg-config').showModal();
        })
        .catch(err => { toaster("Can't download config file"); console.error(err); });
}

function uploadConfigFile() {
    const text = $('config-file').value;
    try {
        JSON.parse(text);
    } catch (e) {
        toaster('Invalid JSON: ' + e.message);
        return;
    }
    progress(true);
    fetch(CONFIG_FILE_PATH, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: text
    })
        .then(() => restart())
        .catch(err => { progress(false); toaster("Can't upload config file"); console.error(err); });
}

/* File manager */
let fileManagerPath = '/';
function openFileManager(path) {
    if (!$('dlg-files').open) $('dlg-files').showModal();
    loadFileManager(path);
}

function loadFileManager(path = fileManagerPath) {
    fileManagerPath = path;
    $('file-manager-path').innerText = path;
    fetch('/fs' + path, { cache: 'no-store' })
        .then(response => response.json())
        .then(data => {
            const up = path !== '/' ?
                `<tr><td><span class="link" onclick="loadFileManager('${path.replace(/[^/]*\/$/, '')}')">..</span></td><td></td><td></td></tr>` : '';
            $('file-manager-list').innerHTML = up + data.map(entry => {
                if (entry.type === 'directory')
                    return `<tr><td><span class="link" onclick="loadFileManager('${path + entry.name}/')">&#128193; ${entry.name}</span></td><td></td><td></td></tr>`;
                return `<tr><td>${entry.name}</td><td>${entry.size}</td>
                        <td><a href="/fs${path}${entry.name}" target="_blank">Download</a>
                        &nbsp; <span class="link" onclick="deleteFile('${path + entry.name}')">Delete</span></td></tr>`;
            }).join('');
        })
        .catch(err => { toaster(`Can't list ${path}`); console.error(err); });
}

function uploadFile() {
    const file = $('file-manager-file').files[0];
    if (!file)
        return;
    progress(true);
    fetch('/fs' + fileManagerPath + file.name, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: file
    })
        .then(() => { progress(false); toaster('Uploaded'); loadFileManager(); })
        .catch(err => { progress(false); toaster("Can't upload file"); console.error(err); });
}

function deleteFile(fullName) {
    if (!confirm(`Delete ${fullName}?`))
        return;
    fetch('/fs' + fullName, { method: 'DELETE' })
        .then(() => { toaster('Deleted'); loadFileManager(); })
        .catch(err => { toaster("Can't delete file"); console.error(err); });
}

/* Camera settings: applied live through /camera/control, persisted to the
 * camera section of config.json on Save. Ranges differ between sensors, null
 * means not supported by that sensor */
const CAMERA_GROUPS = [
    { title: 'Exposure', open: true, settings: [
        { key: 'exposure', label: 'Exposure', type: 'auto-range', value: s => s.aec_value,
          auto: s => s.aec, min: 0, max: s => s.exposure_max },
        { key: 'gain', label: 'Gain', type: 'auto-range', value: s => s.agc_gain,
          auto: s => s.agc, min: 0, max: { OV2640: 30, OV3660: 64 } },
        { key: 'exposure_limit', label: 'Max auto exposure', type: 'range',
          value: s => s.exposure_limit, min: { OV2640: null, OV3660: 1 }, max: s => s.exposure_max,
          title: 'Longest exposure auto exposure may use before adding gain (line periods)' },
        { key: 'gain_ceiling', label: 'Max auto gain', type: 'select',
          options: [2, 4, 8, 16, 32, 64].map(v => [v, v + 'x']),
          value: s => [2, 4, 8, 16, 32, 64].includes(s.gain_ceiling) ? s.gain_ceiling : undefined },
        { key: 'ae_level', label: 'Exposure bias', type: 'range', value: s => s.ae_level,
          min: { OV2640: -2, OV3660: -5 }, max: { OV2640: 2, OV3660: 5 } },
        { key: 'night_mode', label: 'Night mode', type: 'check', value: s => s.aec2 },
    ] },
    { title: 'Color', open: true, settings: [
        { key: 'wb_mode', label: 'White balance', type: 'select', value: s => s.wb_mode,
          options: [[0, 'Auto'], [1, 'Sunny'], [2, 'Cloudy'], [3, 'Office'], [4, 'Home']] },
        { key: 'awb', label: 'Auto white bal.', type: 'check', value: s => s.awb },
        { key: 'awb_gain', label: 'AWB gain', type: 'check', value: s => s.awb_gain },
        { key: 'saturation', label: 'Saturation', type: 'range', value: s => s.saturation,
          min: { OV2640: -2, OV3660: -4 }, max: { OV2640: 2, OV3660: 4 } },
        { key: 'brightness', label: 'Brightness', type: 'range', value: s => s.brightness,
          min: { OV2640: -2, OV3660: -3 }, max: { OV2640: 2, OV3660: 3 } },
        { key: 'contrast', label: 'Contrast', type: 'range', value: s => s.contrast,
          min: { OV2640: -2, OV3660: -3 }, max: { OV2640: 2, OV3660: 3 } },
    ] },
    { title: 'Image', open: true, settings: [
        { key: 'sharpness', label: 'Sharpness', type: 'range', value: s => s.sharpness,
          min: { OV2640: null, OV3660: -3 }, max: { OV2640: null, OV3660: 3 } },
        { key: 'denoise', label: 'Denoise', type: 'range', value: s => s.denoise,
          min: { OV2640: null, OV3660: 0 }, max: { OV2640: null, OV3660: 8 } },
        { key: 'quality', label: 'JPEG quality', type: 'range', value: s => s.quality, min: 6, max: 63,
          title: 'Lower is better quality (bigger frames)' },
        { key: 'lenc', label: 'Lens correction', type: 'check', value: s => s.lenc },
        { key: 'raw_gma', label: 'Gamma', type: 'check', value: s => s.raw_gma },
    ] },
    { title: 'Sensor', open: false, settings: [
        { key: 'bpc', label: 'Black pixel corr.', type: 'check', value: s => s.bpc },
        { key: 'wpc', label: 'White pixel corr.', type: 'check', value: s => s.wpc },
        { key: 'dcw', label: 'Downsize (DCW)', type: 'check', value: s => s.dcw },
    ] },
];
const CAMERA_SETTINGS = CAMERA_GROUPS.flatMap(g => g.settings);
let cameraSensor = null, cameraDirty = false;

function perSensor(v, status) {
    if (typeof v === 'function') return v(status);
    if (v !== null && typeof v === 'object') {
        /* The OV5640 shares the OV3660's ISP and register map */
        if (!(cameraSensor in v) && cameraSensor === 'OV5640') return v.OV3660;
        return v[cameraSensor];
    }
    return v;
}

function setDirty(dirty) {
    cameraDirty = dirty;
    const el = $('dirty-indicator');
    el.innerText = dirty ? 'Unsaved changes' : 'Saved';
    el.classList.toggle('dirty', dirty);
}

function cameraControlValue(setting) {
    const el = $('cam-' + setting.key);
    if (setting.type === 'check') return el.checked ? 1 : 0;
    if (setting.type === 'auto-range' && $('cam-' + setting.key + '-auto').checked) return 'auto';
    return parseInt(el.value);
}

const cameraSetTimers = {};
function cameraSet(setting) {
    const val = cameraControlValue(setting);
    const out = $('cam-' + setting.key + '-value');
    if (out) out.innerText = val === 'auto' ? 'auto' : val;
    if (setting.type === 'auto-range') $('cam-' + setting.key).disabled = (val === 'auto');
    setDirty(true);
    clearTimeout(cameraSetTimers[setting.key]);
    cameraSetTimers[setting.key] = setTimeout(() => {
        fetch(`${CAMERA_CONTROL}?var=${setting.key}&val=${val}`)
            .then(res => { if (!res.ok) toaster(`${setting.label}: not supported by this sensor`); })
            .catch(() => toaster(`Can't set ${setting.label}`));
    }, 200);
}

function controlHtml(st, status) {
    const id = 'cam-' + st.key, v = st.value(status);
    const min = perSensor(st.min, status), max = perSensor(st.max, status);
    switch (st.type) {
    case 'check':
        return `<label class="switch"><input type="checkbox" id="${id}" ${v ? 'checked' : ''}><span></span></label>`;
    case 'select':
        return `<select id="${id}">` +
            (v === undefined ? '<option value="" selected>Default</option>' : '') +
            st.options.map(([ov, ol]) => `<option value="${ov}" ${ov === v ? 'selected' : ''}>${ol}</option>`).join('') +
            '</select>';
    case 'auto-range': {
        const auto = st.auto(status);
        return `<label class="auto-label"><span class="switch"><input type="checkbox" id="${id}-auto" ${auto ? 'checked' : ''}><span></span></span>Auto</label>
                <input type="range" id="${id}" min="${min}" max="${max}" value="${v}" ${auto ? 'disabled' : ''}>`;
    }
    default:
        return `<input type="range" id="${id}" min="${min}" max="${max}" value="${v}">`;
    }
}

function settingSupported(st, status) {
    if (st.type !== 'range' && st.type !== 'auto-range') return true;
    const min = perSensor(st.min, status), max = perSensor(st.max, status);
    return min !== null && max !== null && min !== undefined && max !== undefined;
}

function cameraBuildControls(status) {
    cameraSensor = status.sensor;
    $('camera-sensor').innerText = status.sensor;
    const groups = CAMERA_GROUPS.map(g => {
        const rows = g.settings.filter(st => settingSupported(st, status)).map(st => {
            const hasValue = st.type === 'range' || st.type === 'auto-range';
            const v = st.type === 'auto-range' && st.auto(status) ? 'auto' : st.value(status);
            return `<div class="row" ${st.title ? `title="${st.title}"` : ''}>
                        <label class="name" for="cam-${st.key}">${st.label}</label>
                        <div class="control">${controlHtml(st, status)}</div>
                        <span class="value" id="cam-${st.key}-value">${hasValue ? v : ''}</span>
                    </div>`;
        }).join('');
        return `<details class="group" ${g.open ? 'open' : ''}><summary>${g.title}</summary>${rows}</details>`;
    }).join('') + `
        <details class="group"><summary>Advanced: sensor registers</summary>
            <div class="registers">
                <input type="text" id="reg-addr" placeholder="Address (0x...)" title="OV3660: 16-bit address. OV2640: 0x100 | register for the sensor bank">
                <input type="text" id="reg-mask" placeholder="Mask (0xff)">
                <input type="text" id="reg-value" placeholder="Value">
                <div class="buttons">
                    <button class="button" onclick="cameraReg(false)">Read</button>
                    <button class="button" onclick="cameraReg(true)">Write</button>
                </div>
                <div class="result" id="reg-result">Writes are live only and not saved.</div>
            </div>
        </details>`;
    $('camera-controls').innerHTML = groups;
    CAMERA_SETTINGS.forEach(st => {
        const el = $('cam-' + st.key);
        if (!el) return;
        el.addEventListener(st.type.endsWith('range') ? 'input' : 'change', () => cameraSet(st));
        const auto = $('cam-' + st.key + '-auto');
        if (auto) auto.addEventListener('change', () => cameraSet(st));
    });
    setDirty(false);
}

function cameraReg(write) {
    const addr = $('reg-addr').value.trim(), mask = $('reg-mask').value.trim() || '0xff';
    const value = $('reg-value').value.trim();
    if (!addr) { toaster('Enter a register address'); return; }
    let url = `${CAMERA_REG}?addr=${encodeURIComponent(addr)}&mask=${encodeURIComponent(mask)}`;
    if (write) {
        if (!value) { toaster('Enter a value to write'); return; }
        url += `&val=${encodeURIComponent(value)}`;
    }
    fetch(url, { cache: 'no-store' })
        .then(res => res.ok ? res.json() : Promise.reject(res.statusText))
        .then(r => {
            $('reg-result').innerText =
                `0x${r.addr.toString(16).padStart(4, '0')} = 0x${r.value.toString(16).padStart(2, '0')} (${r.value})`;
        })
        .catch(err => { $('reg-result').innerText = `Failed: ${err}`; });
}

function cameraLoad() {
    fetch(CAMERA_STATUS, { cache: 'no-store' })
        .then(response => response.json())
        .then(status => { cameraBuildControls(status); previewLoop(); })
        .catch(() => {
            $('camera-settings').hidden = true;
            $('preview-empty').innerText = 'No camera';
        });
}

/* Live preview: one snapshot at a time, so a slow link doesn't pile up requests */
let previewEnabled = true, previewTimer = null;
function togglePreview() {
    previewEnabled = !previewEnabled;
    $('preview-toggle-icon').setAttribute('d', previewEnabled ? 'M8 5h3v14H8zM13 5h3v14h-3z' : 'M8 5l11 7-11 7z');
    if (previewEnabled) previewLoop();
}

function previewLoop() {
    clearTimeout(previewTimer);
    if (!previewEnabled || document.hidden) return;
    const img = $('camera-preview');
    const next = () => { previewTimer = setTimeout(previewLoop, 1000); };
    img.onload = () => { $('preview-empty').hidden = true; next(); };
    img.onerror = next;
    img.src = `${CAMERA_STILL}?t=${Date.now()}`;
    fetch(CAMERA_STATUS, { cache: 'no-store' })
        .then(response => response.json())
        .then(s => {
            $('camera-readout').innerText = `exposure ${s.exposure_now} · gain ${s.gain_now.toFixed(1)}x`;
        })
        .catch(() => {});
}
document.addEventListener('visibilitychange', previewLoop);

function cameraSave() {
    progress(true);
    fetch(CONFIG_FILE_PATH, { cache: 'no-store' })
        .then(response => response.json())
        .then(config => {
            config.camera = config.camera || {};
            CAMERA_SETTINGS.forEach(st => {
                const el = $('cam-' + st.key);
                if (!el || (st.type === 'select' && el.value === '')) return;
                const v = cameraControlValue(st);
                config.camera[st.key] = st.type === 'check' ? !!v : v;
            });
            return fetch(CONFIG_FILE_PATH, {
                method: 'POST',
                headers: { 'Content-Type': 'application/octet-stream' },
                body: JSON.stringify(config, null, 2),
            });
        })
        .then(res => {
            progress(false);
            if (!res.ok) throw new Error(res.statusText);
            setDirty(false);
            toaster('Camera settings saved');
        })
        .catch(err => { progress(false); toaster("Can't save camera settings"); console.error(err); });
}

function cameraRevert() {
    if (confirm('Discard live changes and restart with the settings stored in config.json?'))
        restart();
}

window.addEventListener('beforeunload', e => { if (cameraDirty) e.preventDefault(); });

document.addEventListener('DOMContentLoaded', () => {
    getStatus();
    setInterval(getStatus, 15000);
    getLatestReleaseInfo();
    cameraLoad();
});
