// KAAPlay's page: shows C++'s pictures at their time and plays its sound.
//
// C++ (src/player.cpp) decodes ahead and publishes into two uniapi streams:
//   "video"  one YUV picture a slot, meta {s, pts, w, h, ...}; a bitmap subtitle that starts on a
//            picture after it in the same slot (meta.sub)                (renderer.js draws them)
//   "audio"  stereo float chunks, meta {s, pts, n, rate}                  (audio.js plays them)
// Holding a slot (a pending promise) is what keeps C++ from running further ahead. Text subtitles
// come as "subtitle" events, ahead of their time (subtitles.js).
//
// With a native picture (meta.native: C++ drew it from the GPU, under the page; Windows) the
// slot holds only its subtitle: showing it is a "present" event, and the canvas stays transparent.
//
// The sound is the clock: each display refresh shows the latest picture whose time has come.
// Without sound, a wall clock starts at the first picture. Every item carries a serial (`s`); a
// new file, a seek, a step or another speed starts a new one, and whatever carries an older
// serial is dropped.

import { AudioOutput } from './audio.js';
import { decodeBitmapSubtitle } from './color.js';
import { RendererHost } from './renderer-host.js';
import { TextSubtitles } from './subtitles.js';

const app = uniapi.connect({ page: 'player' });
const $ = (id) => document.getElementById(id);

const host = new RendererHost($('video'), {
    onChange: () => {
        layout();
        refreshPicture();
    },
    onNotice: (text) => toast(text),
});
const audio = new AudioOutput();
const subtitles = new TextSubtitles($('subtitle'));

const state = {
    serial: 0,
    info: null,              // the open file, from "opened"
    config: null,            // configure()'s answer
    paused: false,
    ended: false,
    eofSerial: -1,
    startTime: 0,            // where the current serial starts
    pendingTarget: 0,        // the latest seek asked for (its serial may not be known yet)
    frames: [],              // pictures waiting for their time: {pts, bytes, meta, sub, release}
    drawnSerial: -1,         // a picture of the current serial has been drawn
    lastPts: 0,
    lastMeta: null,
    aspect: 16 / 9,
    wall: { pts: 0, at: 0, running: false },
    soundOut: -1,            // the serial whose sound ran out before its pictures: the wall clock goes on
    soundOutSince: 0,
    endingSince: 0,
    speed: 1,
    stepped: false,          // paused on a picture reached by stepping: time is its pts
    stepPts: 0,
    loop: { in: null, out: null },
    loopSeeking: false,
    repeat: false,
    reopenPaused: null,      // opening the same file again with other tracks: stay paused?
    exporting: false,
    fullscreen: false,
    volume: savedVolume(),   // dB, on the meters' scale (VOLUME_OFF: none)
    muted: localStorage.getItem('kaaplay.muted') === '1',
    stats: { drawn: 0, dropped: 0, hw: false, frameMs: 1000 / 60, lastTick: 0 },
};

// The volume is in dB, from VOLUME_OFF (nothing) to a little above 0 dB; it was a 0..1 amount whose
// square was the gain before (kept as 'kaaplay.volume'), read once into dB.
function savedVolume() {
    const db = localStorage.getItem('kaaplay.volumeDb');
    if (db !== null && Number.isFinite(Number(db))) return Number(db);
    const old = localStorage.getItem('kaaplay.volume');
    if (old !== null && Number(old) > 0) return Math.max(-45, 40 * Math.log10(Math.min(1, Number(old))));
    return 0;
}

const hasAudio = () => !!(state.info && state.info.audio);
const hasVideo = () => !!(state.info && state.info.video);
const duration = () => (state.info && state.info.duration) || 0;

// --- Streams and events from C++ (registered at once, before the page connects) ---------------

// A new serial: what belongs to the old one goes. `known`: it belongs to the open file (a seek,
// a step, a speed); not known: its first picture or sound came before "opened" (another file,
// which may or may not have video: the sound waits for "opened" or a picture).
function startSerial(serial, start, known = true) {
    if (serial <= state.serial) return;
    state.serial = serial;
    state.startTime = start;
    for (const frame of state.frames) frame.release();
    state.frames = [];
    state.drawnSerial = -1;
    state.ended = false;
    state.endingSince = 0;
    audio.flush(serial, start);
    state.wall = { pts: start, at: performance.now(), running: false };
    state.awaitPicture = known ? hasVideo() : true;
    state.awaitSince = performance.now();
    updateAudioGate();
    updatePlayState();
}

// The sound waits for the first picture after opening, seeking or a speed change (at most a
// second): with heavy video that picture takes longer than the sound to come, and pictures that
// start late never catch up.
function updateAudioGate() {
    if (!state.paused && !state.awaitPicture) audio.play();
    else audio.pause();
}

app.stream('video', (bytes, meta) => {
    if (meta.s < state.serial) return undefined;  // stale: the slot goes straight back
    if (meta.s > state.serial) startSerial(meta.s, state.pendingTarget, false);
    // A subtitle in the slot is copied out now: the slot goes back once the picture is drawn.
    const sub = meta.sub !== undefined ? decodeBitmapSubtitle(bytes, meta.sub) : undefined;
    return new Promise((resolve) => state.frames.push({ pts: meta.pts, bytes, meta, sub, release: resolve }));
});

app.stream('audio', (bytes, meta) => {
    if (meta.s < state.serial) return undefined;
    if (meta.s > state.serial) startSerial(meta.s, state.pendingTarget, false);
    return audio.push(bytes, meta);
});

app.on('opened', (info) => {
    state.info = info;
    state.pendingTarget = info.start || 0;
    startSerial(info.s, info.start || 0);
    if (!info.video) state.awaitPicture = false;  // (its sound may have come first: no picture to wait for)
    state.eofSerial = -1;
    state.lastPts = info.start || 0;
    state.stepped = false;
    state.stats.drawn = 0;
    state.stats.dropped = 0;
    state.stats.hw = false;
    const reopened = state.reopenPaused !== null;
    if (!reopened) clearLoop();  // (the same file with other tracks keeps its points)
    host.renderer.clear();
    subtitles.reset(info.token);
    if (info.video) state.aspect = info.video.width / info.video.height;
    if (!reopened) view.fit = true;  // (a file opened again with other tracks keeps its zoom)
    document.body.classList.remove('empty');
    wakeControls();  // (shown as the file opens; they go once the pointer rests, if it plays)
    document.body.classList.toggle('audio', !info.video);
    $('audio-only').hidden = !!info.video;
    $('audio-name').textContent = info.name;
    $('audio-details').textContent = info.audio
        ? `${info.audio.codec} · ${info.audio.sampleRate / 1000} kHz · ${info.audio.channels} ch` : '';
    $('title').textContent = info.name;
    $('duration').textContent = timecode(info.duration);
    $('seek').classList.toggle('disabled', !(info.duration > 0 && info.seekable));
    $('seek').setAttribute('aria-valuemax', String(Math.round(info.duration || 0)));
    layout();
    setPaused(reopened ? state.reopenPaused : false);
    state.reopenPaused = null;
    updateFrameButtons();
    updateNeighbours();
    if (!$('menu').hidden) renderMenu();
    wakeControls();
});

app.on('eof', ({ s }) => { state.eofSerial = s; });
app.on('subtitle', (event) => subtitles.add(event));

app.on('error', ({ message, name }) => {
    state.reopenPaused = null;
    closed();  // (C++ stopped the file that was playing before it tried this one)
    toast(name ? `Can't play ${name}: ${message}` : message, true);
});

app.on('closed', () => closed());

function closed() {
    state.info = null;
    for (const frame of state.frames) frame.release();
    state.frames = [];
    host.renderer.clear();
    subtitles.reset(null);
    clearLoop();
    document.body.classList.add('empty');
    document.body.classList.remove('audio', 'playing', 'ended');
    wakeControls();  // (the opening screen: the controls go once the pointer rests)
    $('audio-only').hidden = true;
    $('title').textContent = '';
    updateFrameButtons();
    updateNeighbours();
}

app.on('export', ({ progress }) => {
    if (state.exporting) toast(`Exporting… ${Math.round(progress * 100)} %`, false, 60000);
});

const savedWaiters = [];
app.on('saved', (result) => {
    if (result.path) toast(`Saved ${result.path}`);
    else toast(`Can't save the frame: ${result.error}`, true);
    savedWaiters.splice(0).forEach((resolve) => resolve(result));
});

// Tell C++ what this page can do; it opens a file given on the command line once it knows.
app.ready.then(async () => {
    await audio.ready.catch(() => {});
    state.config = await app.native.configure({ sampleRate: audio.sampleRate, norm16: !!host.norm16 });
    audio.setSilent(!!state.config.mute);
    document.documentElement.classList.toggle('native', !!state.config.native);
    sendVideoRect(true);
    // #if TESTS
    if (state.config.selftest) {
        const { runSelfTest } = await import('./selftest.js');
        runSelfTest(window.kaaplay, state.config.selftest);
    }
    // #endif
});

// --- The clock and the picture loop ------------------------------------------------------------

function clockNow() {
    if (state.stepped) return state.stepPts;
    if (hasAudio()) {
        const t = audio.time();  // null until the sound of this serial has started
        if (!soundRanOut(t)) return t;
    }
    const wall = state.wall;
    return wall.running ? wall.pts + ((performance.now() - wall.at) / 1000) * state.speed : wall.pts;
}

// The sound stopped and pictures wait past it: its stream ends before the picture's (a phone's
// clip, 0.1 s shorter, say), or the sound has a gap. Its clock would stand still there, the last
// pictures never due, and the end (and repeat) never come; so from where the sound stopped the
// wall clock goes on, until the sound moves again.
function soundRanOut(t) {
    if (state.soundOut === state.serial) {
        if (!audio.moving()) return true;
        state.soundOut = -1;  // the sound again: its clock
    }
    const next = state.frames[0];
    if (t === null || state.paused || !audio.drained() || !next || next.pts <= t) {
        state.soundOutSince = 0;
        return false;
    }
    const now = performance.now();
    if (!state.soundOutSince) state.soundOutSince = now;
    if (now - state.soundOutSince < 100) return false;  // (not a moment's gap between chunks)
    state.soundOut = state.serial;
    state.soundOutSince = 0;
    state.wall = { pts: t, at: now, running: true };
    return true;
}

// The wall clock is time: no sound, or the sound ran out.
const onWallClock = () => !hasAudio() || state.soundOut === state.serial;

const isDetached = (bytes) => bytes.buffer.detached === true || (bytes.byteLength === 0 && bytes.buffer.byteLength === 0);
// A native picture needs no bytes (its subtitle was copied out when it came).
const isGone = (frame) => !frame.meta.native && isDetached(frame.bytes);

function showFrame(frame) {
    if (isGone(frame)) {
        frame.release();
        return;
    }
    try {
        if (frame.meta.native) {
            app.emit('present', { id: frame.meta.native });
            host.renderer.showNative();
        } else {
            host.renderer.upload(frame.bytes, frame.meta);
        }
        if (frame.sub !== undefined) host.renderer.setSubtitle(frame.sub);
    } finally {
        frame.release();
    }
    if (Math.abs(frame.meta.aspect - state.aspect) > 0.001) {
        state.aspect = frame.meta.aspect;
        layout();
    }
    fitWindow();
    host.renderer.draw();
    state.drawnSerial = frame.meta.s;
    state.lastPts = frame.pts;
    state.lastMeta = frame.meta;
    state.stats.drawn++;
    state.stats.hw = frame.meta.hw;
}

// A picture passed over: its subtitle still counts (it may start or end the one shown).
function skipFrame(frame) {
    if (frame.sub !== undefined) host.renderer.setSubtitle(frame.sub);
    frame.release();
    state.stats.dropped++;
}

function tick(now) {
    const stats = state.stats;
    if (stats.lastTick) stats.frameMs += ((now - stats.lastTick) - stats.frameMs) * 0.05;
    stats.lastTick = now;

    const frames = state.frames;
    // A picture whose memory has gone (its stream was replaced: another file with another picture
    // size, before that file's own pictures arrived) can't be drawn: its slot just goes back.
    for (let i = frames.length - 1; i >= 0; i--) {
        if (isGone(frames[i])) frames.splice(i, 1)[0].release();
    }
    if (state.drawnSerial !== state.serial) {
        // The first picture after opening, seeking or stepping shows at once, even paused.
        const first = frames.shift();
        if (first) {
            if (!hasAudio()) state.wall = { pts: first.pts, at: now, running: !state.paused };
            if (state.stepped) state.stepPts = first.pts;
            showFrame(first);
        }
    }
    // The sound starts once the first picture shows and two more are ready (a little headroom for
    // heavy video), or after a second whatever there is.
    if (state.awaitPicture && ((state.drawnSerial === state.serial && frames.length >= 2) || now - state.awaitSince > 1000)) {
        state.awaitPicture = false;
        updateAudioGate();
    }
    if (state.drawnSerial !== state.serial) {
        // (waiting for the first picture)
    } else if (!state.paused && !state.awaitPicture) {
        const t = clockNow();
        if (t !== null) {
            // The latest picture due by the middle of the coming refresh; older ones are skipped.
            const due = t + (Math.min(stats.frameMs, 50) / 2000) * state.speed;
            let pick = null;
            while (frames.length && frames[0].pts <= due) {
                if (pick) skipFrame(pick);
                pick = frames.shift();
            }
            if (pick) showFrame(pick);
            checkLoop(t);
        }
    }
    checkEnded(now);
    updateTime();
    subtitles.update(state.info ? currentTime() : null);
    drawMeters();
}

function checkLoop(t) {
    // An out point set: round from it to the in point (or the start). Without one the range ends
    // with the file (and repeat goes back to the in point).
    if (state.loop.out === null || state.loopSeeking || t < state.loop.out) return;
    state.loopSeeking = true;
    seek(loopRange().in, true).finally(() => { state.loopSeeking = false; });
}

function checkEnded(now) {
    if (!state.info || state.ended || state.paused || state.eofSerial !== state.serial) {
        state.endingSince = 0;
        return;
    }
    const done = state.frames.length === 0 && (!hasAudio() || audio.drained());
    if (!done) {
        state.endingSince = 0;
    } else if (!state.endingSince) {
        state.endingSince = now;
    } else if (now - state.endingSince > 150) {
        state.endingSince = 0;
        if (state.repeat) {
            seek(state.loop.in ?? 0, true);
            return;
        }
        state.ended = true;
        state.paused = true;
        audio.pause();
        updatePlayState();
        wakeControls();
    }
}

// The next frame is asked for first, and a tick that throws doesn't stop the loop: a dead loop
// would leave only the backup timer below drawing, a few pictures a second, for good.
let tickErrors = 0;
function safeTick(now) {
    try {
        tick(now);
    } catch (err) {
        if (tickErrors++ < 5) console.error('KAAPlay: a tick failed', err);
    }
}
function loop(now) {
    requestAnimationFrame(loop);
    safeTick(now);
}
requestAnimationFrame(loop);
// A hidden or minimised window gets no animation frames; keep time (and the sound) going.
setInterval(() => {
    const now = performance.now();
    if (now - state.stats.lastTick > 200) safeTick(now);
}, 100);

// C++ decodes while hidden only as fast as this clock goes (src/player.cpp, waitForClock).
setInterval(() => {
    if (!state.info) return;
    const moving = !state.paused && (onWallClock() ? state.wall.running : audio.moving());
    app.emit('clock', { t: currentTime(), rate: state.speed, moving, s: state.serial });
}, 250);
document.addEventListener('visibilitychange', () => app.native.hidden(document.hidden).catch(() => {}));

// --- Playback control --------------------------------------------------------------------------

function currentTime() {
    if (!state.info) return 0;
    const t = clockNow();
    if (t !== null) return t;
    return state.drawnSerial === state.serial ? state.lastPts : state.startTime;
}

function setPaused(paused) {
    if (!state.info) return;
    const now = performance.now();
    if (!paused && state.ended) {
        state.ended = false;
        seek(state.loop.in ?? 0, true);
    } else if (!paused && state.stepped) {
        // Stepping showed a picture the sound isn't at: play on from that picture.
        const at = state.stepPts;
        state.stepped = false;
        seek(at, true);
    }
    if (onWallClock()) {
        const pts = clockNow() ?? state.lastPts;
        state.wall = { pts, at: now, running: !paused && state.drawnSerial === state.serial };
    }
    state.paused = paused;
    updateAudioGate();
    updatePlayState();
    wakeControls();
}

const togglePause = () => setPaused(!state.paused);

async function seek(seconds, exact) {
    if (!state.info || !state.info.seekable) return;
    const end = duration();
    const target = Math.max(0, end > 0 ? Math.min(seconds, end - 0.05) : seconds);
    state.pendingTarget = target;
    state.ended = false;
    state.stepped = false;
    const serial = await app.native.seek(target, exact);
    if (serial) startSerial(serial, target);
    updateAudioGate();
}

const seekBy = (delta) => seek(currentTime() + delta, true);

// One picture on or back. On: the next picture C++ already sent, if there is one; otherwise (and
// back) C++ finds it, from its step cache when it can.
async function step(direction) {
    if (!state.info || !hasVideo()) return;
    if (!state.paused) setPaused(true);
    if (direction > 0 && state.drawnSerial === state.serial && state.frames.length) {
        const next = state.frames.shift();
        state.stepped = true;
        state.stepPts = next.pts;
        showFrame(next);
        return;
    }
    const from = state.drawnSerial === state.serial ? state.lastPts : currentTime();
    const result = await app.native.step(direction, from);
    if (!result.s) return;
    state.pendingTarget = result.pts;
    state.stepped = true;
    state.stepPts = result.pts;
    startSerial(result.s, result.pts);
}

// --- Playback speed: a value above a wheel, as MLVRaw Lab's ------------------------------------
//
// ¼× to 4× on a wheel turned in octaves (its turn is log2 of the speed): dragged, it turns freely
// (Ctrl: four times finer) and snaps to 1× near the middle; scrolled, it steps (speedStep).
// Double-click it, or click the value: 1×. C++ starts a new serial at each change (the sound
// queued at the old speed goes), so a drag sends a few a second, not every move.

const SPEED_LOWEST = 0.25;
const SPEED_HIGHEST = 4;
let speedTurn = 0;           // where the wheel is turned to (log2 of the speed, unsnapped)
let speedSent = 1;           // the speed C++ plays at
let speedSentAt = 0;
let speedTimer = 0;

const formatSpeed = (rate) => `${Number(rate.toFixed(2))}×`;

// The scroll wheel's steps: above 1× whole speeds (2×, 3×, 4×; Ctrl: quarters), below 1×
// quarters (0.75×, 0.5×, 0.25×; Ctrl: tenths); a speed between steps goes to the next one that
// way, and passing 1× stops there.
function speedStep(speed, up, fine) {
    const eps = 1e-6;
    const above = speed > 1 + eps || (speed >= 1 - eps && up);
    const grid = above ? (fine ? 0.25 : 1) : (fine ? 0.1 : 0.25);
    let next = up ? (Math.floor(speed / grid + eps) + 1) * grid : (Math.ceil(speed / grid - eps) - 1) * grid;
    if ((speed < 1 - eps && next > 1) || (speed > 1 + eps && next < 1)) next = 1;
    return Math.min(SPEED_HIGHEST, Math.max(SPEED_LOWEST, Math.round(next * 100) / 100));
}

// Sets the speed; at once (`now`), or for a drag, a few times a second. The promise settles once
// C++ plays at it.
function setSpeed(rate, now = true) {
    speedTurn = Math.log2(Math.min(SPEED_HIGHEST, Math.max(SPEED_LOWEST, rate)));
    return applySpeed(now);
}

function applySpeed(now = true) {
    speedTurn = Math.min(Math.log2(SPEED_HIGHEST), Math.max(Math.log2(SPEED_LOWEST), speedTurn));
    const rate = Math.abs(speedTurn) < 0.04 ? 1 : Math.round(2 ** speedTurn * 100) / 100;
    if (rate !== state.speed) {
        if (onWallClock()) {  // the wall clock goes on from here at the new rate
            const at = clockNow() ?? state.lastPts;
            state.wall = { pts: at, at: performance.now(), running: state.wall.running };
        }
        state.speed = rate;
    }
    showSpeed();
    clearTimeout(speedTimer);
    const wait = now ? 0 : Math.max(0, 180 - (performance.now() - speedSentAt));
    if (wait === 0) return sendSpeed();
    speedTimer = setTimeout(sendSpeed, wait);
    return Promise.resolve();
}

async function sendSpeed() {
    const rate = state.speed;
    if (!state.info) {  // nothing open: the next file plays at it
        speedSent = rate;
        await app.native.speed(rate, 0).catch(() => {});
        return;
    }
    if (rate === speedSent) return;
    speedSent = rate;
    speedSentAt = performance.now();
    const at = currentTime();
    state.pendingTarget = at;
    const serial = await app.native.speed(rate, at);
    if (serial) startSerial(serial, at);
    updateAudioGate();
}

function showSpeed() {
    const text = formatSpeed(state.speed);
    $('speed-value').textContent = text;
    $('speed-wheel').setAttribute('aria-valuetext', text);
    $('speed-value').closest('.speed').classList.toggle('changed', state.speed !== 1);
    drawRoller($('speed-wheel'), speedTurn * 0.9);
}

const stepSpeed = (direction, fine = false) => setSpeed(speedStep(state.speed, direction > 0, fine));

// A roller, as under a grading panel's colour wheels (MLVRaw Lab's shared/web/js/grade.js): a
// ridged cylinder whose ridges roll round as it turns.
function drawRoller(canvas, turn) {
    const dpr = window.devicePixelRatio || 1;
    const w = Math.round(canvas.clientWidth * dpr);
    const h = Math.round(canvas.clientHeight * dpr);
    if (!w || !h) return;
    if (canvas.width !== w || canvas.height !== h) {
        canvas.width = w;
        canvas.height = h;
    }
    const g = canvas.getContext('2d');
    // The body: a cylinder lit from the front (lighter in the middle, dark at its sides).
    const body = g.createLinearGradient(0, 0, w, 0);
    body.addColorStop(0, '#0f1013');
    body.addColorStop(0.5, '#2c3038');
    body.addColorStop(1, '#0f1013');
    g.clearRect(0, 0, w, h);
    g.fillStyle = body;
    g.beginPath();
    g.roundRect(0, 0, w, h, 3 * dpr);
    g.fill();
    // The ridges round its surface: a ridge at angle a shows at x = middle + radius × sin(a),
    // brighter as it faces the front (cos(a)).
    const ridges = 36;
    const phase = turn * Math.PI;
    const full = 2 * Math.PI;
    const r = w / 2 - 2 * dpr;
    g.lineCap = 'round';
    for (let k = 0; k < ridges; k++) {
        let a = ((((k / ridges) * full + phase) % full) + full) % full;
        if (a > Math.PI) a -= full;
        if (Math.abs(a) >= Math.PI / 2) continue;  // round the back
        const facing = Math.cos(a);
        const x = w / 2 + r * Math.sin(a);
        g.strokeStyle = `rgba(210, 216, 226, ${0.08 + 0.5 * facing * facing})`;
        g.lineWidth = Math.max(1, dpr * (0.6 + 0.9 * facing));
        g.beginPath();
        g.moveTo(x, 2.5 * dpr);
        g.lineTo(x, h - 2.5 * dpr);
        g.stroke();
    }
    // Top and bottom edges a little lighter, as the rim of a wheel.
    g.strokeStyle = 'rgba(255, 255, 255, 0.07)';
    g.lineWidth = dpr;
    g.beginPath();
    g.roundRect(dpr / 2, dpr / 2, w - dpr, h - dpr, 3 * dpr);
    g.stroke();
}

{
    const wheel = $('speed-wheel');
    let dragX = null;
    wheel.addEventListener('pointerdown', (event) => {
        if (event.button !== 0) return;
        dragX = event.clientX;
        wheel.setPointerCapture(event.pointerId);
    });
    wheel.addEventListener('pointermove', (event) => {
        if (dragX === null) return;
        speedTurn += (event.clientX - dragX) / (event.ctrlKey ? 640 : 160);
        dragX = event.clientX;
        applySpeed(false);
    });
    const end = () => {
        if (dragX === null) return;
        dragX = null;
        applySpeed(true);  // (where it was let go, at once)
    };
    wheel.addEventListener('pointerup', end);
    wheel.addEventListener('pointercancel', end);
    let wheelSum = 0;  // a touchpad's small deltas, until they make a notch
    wheel.addEventListener('wheel', (event) => {
        event.preventDefault();
        event.stopPropagation();  // (not the picture's volume wheel)
        const delta = Math.abs(event.deltaY) >= Math.abs(event.deltaX) ? -event.deltaY : event.deltaX;  // up, right: faster
        const px = event.deltaMode === 1 ? delta * 33 : event.deltaMode === 2 ? delta * 100 : delta;
        let notches;
        if (Math.abs(px) >= 50) {
            notches = Math.sign(px) * Math.max(1, Math.round(Math.abs(px) / 100));
            wheelSum = 0;
        } else {
            wheelSum += px;
            notches = Math.trunc(wheelSum / 50);
            wheelSum -= notches * 50;
        }
        if (!notches) return;
        let speed = state.speed;
        for (let i = 0; i < Math.abs(notches); i++) speed = speedStep(speed, notches > 0, event.ctrlKey);
        setSpeed(speed);
    }, { passive: false });
    wheel.addEventListener('dblclick', () => setSpeed(1));
    wheel.setAttribute('role', 'slider');
    wheel.setAttribute('aria-label', 'Playback speed');
    new ResizeObserver(() => requestAnimationFrame(showSpeed)).observe(wheel);
    $('speed-value').addEventListener('click', () => setSpeed(1));
}

// --- Tracks ------------------------------------------------------------------------------------

function trackLabel(track) {
    const parts = [track.title, track.language, track.codec];
    if (track.channels) parts.push(`${track.channels} ch`);
    return parts.filter(Boolean).join(' · ') || `Track ${track.index}`;
}

// Opens the file again with these tracks (-2: none) where it is now.
async function selectTracks(audioIndex, subtitleIndex) {
    if (!state.info) return;
    state.reopenPaused = state.paused;
    await app.native.tracks(audioIndex, subtitleIndex, currentTime());
}

const currentSubtitle = () => (state.info && state.info.subtitleTrack >= 0 ? state.info.subtitleTrack : -2);
const currentAudio = () => (state.info && state.info.audioTrack >= 0 ? state.info.audioTrack : -2);

function cycleAudio() {
    const tracks = state.info ? state.info.tracks.audio : [];
    if (tracks.length < 2) {
        toast(tracks.length ? 'This file has one audio track' : 'This file has no audio');
        return;
    }
    const at = tracks.findIndex((t) => t.index === state.info.audioTrack);
    const next = tracks[(at + 1) % tracks.length];
    toast(`Audio: ${trackLabel(next)}`);
    selectTracks(next.index, currentSubtitle());
}

function cycleSubtitles() {
    const tracks = state.info ? state.info.tracks.subtitles : [];
    if (!tracks.length) {
        toast('This file has no subtitles');
        return;
    }
    const options = [-2, ...tracks.map((t) => t.index)];
    const next = options[(options.indexOf(currentSubtitle()) + 1) % options.length];
    const track = tracks.find((t) => t.index === next);
    toast(track ? `Subtitles: ${trackLabel(track)}` : 'Subtitles off');
    selectTracks(currentAudio(), next);
}

// --- In and out points, repeat -----------------------------------------------------------------

// The range as MLVRaw Lab has it: always one, the whole file until a point is set; a point not
// set is the file's edge (in: the start, out: the end).
function loopRange() {
    return { in: state.loop.in ?? 0, out: state.loop.out ?? duration() };
}
const hasLoopRange = () => state.loop.in !== null || state.loop.out !== null;

// As MLVRaw Lab's setIn / setOut: the in point never past the out point, nor the out point before
// the in point (here, clamped to it).
function setLoopPoint(which, at = currentTime()) {
    if (!state.info) return;
    const r = loopRange();
    state.loop[which] = which === 'in' ? Math.min(at, r.out) : Math.max(at, r.in);
    toast(`${which === 'in' ? 'In' : 'Out'} point ${formatTime(state.loop[which], true)}`);
    updateLoopMarks();
}

function clearLoop() {
    state.loop = { in: null, out: null };
    updateLoopMarks();
}

// One point back to the file's edge (Alt+click on its button).
function clearLoopPoint(which) {
    if (state.loop[which] === null) return;
    state.loop[which] = null;
    toast(`${which === 'in' ? 'In' : 'Out'} point cleared`);
    updateLoopMarks();
}

function toggleRepeat() {
    state.repeat = !state.repeat;
    toast(state.repeat ? 'Repeat on' : 'Repeat off');
    updateRangeButtons();
}

// The range painted on the seek bar (as MLVRaw Lab's showPosition): from in to out, while it isn't
// the whole file. In set alone: from it to the end; out alone: from the start to it.
function updateLoopMarks() {
    const seekBar = $('seek');
    const end = duration();
    const r = loopRange();
    const fraction = (t) => (end > 0 ? Math.min(1, Math.max(0, t / end)) : 0);
    seekBar.style.setProperty('--from', hasLoopRange() ? fraction(r.in).toFixed(5) : '0');
    seekBar.style.setProperty('--to', hasLoopRange() ? fraction(r.out).toFixed(5) : '1');
    seekBar.querySelector('.loop').hidden = !hasLoopRange();
    updateRangeButtons();
}

// The in and out buttons lit while their point is set, repeat pressed.
function updateRangeButtons() {
    const { in: a, out: b } = state.loop;
    $('mark-in').classList.toggle('set', a !== null);
    $('mark-out').classList.toggle('set', b !== null);
    const how = 'Alt+click clears it, a double-click clears both (\\)';
    $('mark-in').title = a === null ? `Set the in point ([) — ${how}` : `In point ${formatTime(a, true)}: click to move it here ([); ${how}`;
    $('mark-out').title = b === null ? `Set the out point (]) — ${how}` : `Out point ${formatTime(b, true)}: click to move it here (]); ${how}`;
    $('seek').classList.toggle('ranged', a !== null || b !== null);
    $('repeat').setAttribute('aria-pressed', String(state.repeat));
    $('mark-in').disabled = !state.info;
    $('mark-out').disabled = !state.info;
}

// --- Saving a frame, exporting a range ---------------------------------------------------------

// The picture shown, with its subtitle, at the video's own size, read back from the renderer into
// C++'s sink, which encodes it as PNG. `path` skips the dialog (the self-test's).
async function saveFrame(path = '') {
    const meta = state.lastMeta;
    if (!state.info || !hasVideo() || !meta) {
        toast('No picture to save');
        return null;
    }
    const { w, h } = meta;
    await app.native.stillSink(w, h);
    const sink = app.sink('still');
    const slot = await sink.acquire();
    host.renderer.readback(w, h, slot.bytes);
    const stem = state.info.name.replace(/\.[^.]+$/, '');
    const saved = new Promise((resolve) => savedWaiters.push(resolve));
    // Native: the readback holds only the subtitle; C++ puts the GPU's picture under it.
    const native = !!meta.native;
    sink.publish(slot, w * h * 4, { w, h, native, name: `${stem} ${formatTime(state.lastPts, true).replace(/:/g, '.')}`, path });
    return saved;
}

async function exportRange(path = '') {
    if (!state.info) return null;
    if (!hasLoopRange()) {
        toast('Set an in point ([) or an out point (]) first');
        return null;
    }
    const { in: a, out: b } = loopRange();
    state.exporting = true;
    try {
        const result = await app.native.exportRange(a, b, path);
        if (result) toast(`Exported ${result.path}`);
        else toast('Export cancelled');
        return result;
    } catch (err) {
        toast(`Can't export: ${err.message || err}`, true);
        return null;
    } finally {
        state.exporting = false;
    }
}

// --- The clips beside this one in its folder ---------------------------------------------------

const neighbours = { previous: null, next: null };

// Asks C++ which clips are before and after this one, for the buttons' state and names.
async function updateNeighbours() {
    const found = state.info ? await app.native.neighbours().catch(() => null) : null;
    neighbours.previous = found ? found.previous : null;
    neighbours.next = found ? found.next : null;
    const set = (id, name, label, key) => {
        $(id).disabled = !name;
        $(id).title = name ? `${label}: ${name} (${key})` : `${label} clip in the folder (${key}): none`;
    };
    set('previous-clip', neighbours.previous, 'Previous', 'P');
    set('next-clip', neighbours.next, 'Next', 'N');
}

async function openNeighbour(direction) {
    if (!state.info) return false;
    const opened = await app.native.openNeighbour(direction);
    if (!opened) toast(direction < 0 ? 'This is the first clip in the folder' : 'This is the last clip in the folder');
    return opened;
}

// The frame buttons step pictures: only with video.
function updateFrameButtons() {
    $('frame-back').disabled = !hasVideo();
    $('frame-forward').disabled = !hasVideo();
    updateRangeButtons();
}

// --- Other actions -----------------------------------------------------------------------------

async function openFile(path) {
    try {
        await app.native.open(path);
    } catch (err) {
        toast(String(err.message || err), true);
    }
}

async function toggleFullscreen(on) {
    state.fullscreen = await app.native.fullscreen(on);
    document.body.classList.toggle('fullscreen', state.fullscreen);
}

// The meters' scale: 30 dots across the width, 1.5 dB each, from -36 dB; 0 dB after the 24th, under
// the last six (five hot, then the clip dot). The fader (dB) lies on the same scale: its knob's
// centre at a level's place there, so 0 dB sits right under the meters' 0 dB, and it goes up to
// about +9 dB.
const METER_DOTS = 30;
const METER_ZERO = 24;  // dots under 0 dB
const METER_STEP = 1.5;  // dB a dot
const METER_FLOOR = -METER_ZERO * METER_STEP;
const VOLUME_STEP = 1.5;  // dB a key press or wheel step
let volumeLimits = { min: -35, max: 8.5 };  // dB at the slider's ends (where its knob's centre can go)

function placeFader() {
    const slider = $('volume');
    const width = slider.clientWidth;
    if (!width) return;
    const radius = 4.5;  // half the knob (player.css: 9 px)
    const span = METER_DOTS * METER_STEP;
    volumeLimits = { min: METER_FLOOR + (span * radius) / width, max: METER_FLOOR + (span * (width - radius)) / width };
    slider.min = String(volumeLimits.min);
    slider.max = String(volumeLimits.max);
    setVolume(state.volume, state.muted);
}

const volumeOff = (db) => db <= volumeLimits.min + 0.01;
const volumeText = (db) => (volumeOff(db) ? 'Volume off' : `Volume ${db > 0 ? '+' : ''}${db.toFixed(1)} dB`);

function setVolume(db, muted = state.muted) {
    // In 0.5 dB steps (0 and the marks' levels exact), within the slider's ends.
    const stepped = Math.round((Number.isFinite(db) ? db : 0) * 2) / 2;
    state.volume = Math.min(volumeLimits.max, Math.max(volumeLimits.min, stepped));
    state.muted = muted;
    const off = volumeOff(state.volume);
    audio.setVolume(off ? 0 : 10 ** (state.volume / 20), state.muted);
    localStorage.setItem('kaaplay.volumeDb', String(state.volume));
    localStorage.setItem('kaaplay.muted', state.muted ? '1' : '0');
    const slider = $('volume');
    const shown = state.muted ? volumeLimits.min : state.volume;
    slider.value = String(shown);
    const fraction = (shown - volumeLimits.min) / (volumeLimits.max - volumeLimits.min);
    slider.style.setProperty('--level', `${fraction * 100}%`);
    const mute = $('mute');
    mute.classList.toggle('muted', state.muted || off);
    mute.classList.toggle('low', state.volume < -12);
    mute.title = state.muted ? 'Unmute (M)' : 'Mute (M)';
}

// The renderer changed (the GPU came back, or drawing moved to the CPU): its picture is gone, so
// a paused player asks for the one it was showing again.
function refreshPicture() {
    if (!state.info || !hasVideo()) return;
    if (state.paused) seek(state.stepped ? state.stepPts : currentTime(), true);
}

// --- Layout and display ------------------------------------------------------------------------

// How the picture is shown: fitted into the window, or zoomed. Zoomed, `zoom` is screen pixels per
// video pixel (1: 1:1) and (cx, cy) the point of the picture (0..1 across it) at the window's
// centre; panning moves that point, zooming keeps the one under the cursor where it is.
const view = { fit: true, zoom: 1, cx: 0.5, cy: 0.5 };
const ZOOM_MAX = 8;  // 800%, or 4× the fit where that is more
const ZOOM_PIXELS_MAX = 32000;  // the picture's longer side on screen at most (Direct3D's viewport: 32767)

// The video's height in its own pixels (rows): 1:1 shows each of them on one screen pixel.
const videoRows = () => (state.info && state.info.video ? state.info.video.height : 0);

// The zoom that fits the picture into the window (screen pixels per video pixel).
function fitZoom() {
    const stage = $('stage');
    const rows = videoRows();
    if (!rows) return 1;
    const h = Math.min(stage.clientHeight, stage.clientWidth / state.aspect);
    return (h * (window.devicePixelRatio || 1)) / rows;
}

// Where the picture goes in the stage (CSS pixels), fitted or zoomed. Zoomed, a picture larger than
// the window stays over all of it (no black beside it on that side), and (cx, cy) follows.
function placement() {
    const stage = $('stage');
    const width = stage.clientWidth;
    const height = stage.clientHeight;
    let w = width;
    let h = width / state.aspect;
    if (h > height) {
        h = height;
        w = height * state.aspect;
    }
    if (view.fit || !videoRows()) return { x: (width - w) / 2, y: (height - h) / 2, w, h, width, height };
    h = (videoRows() * view.zoom) / (window.devicePixelRatio || 1);
    w = h * state.aspect;
    const place = (size, room, centre) => (size <= room ? (room - size) / 2
                                                         : Math.min(0, Math.max(room - size, room / 2 - centre * size)));
    const x = place(w, width, view.cx);
    const y = place(h, height, view.cy);
    view.cx = (width / 2 - x) / w;
    view.cy = (height / 2 - y) / h;
    return { x, y, w, h, width, height };
}

// Linux (WebKitGTK): where the picture was and no longer is (fitted, it filled the window; at 1:1
// it is smaller, black beside it), the old picture went on showing, on and off, for a second or
// two: the engine did not paint that part of the page anew in each of the buffers it swaps
// between until something else changed there. So when the picture's place changes, the stage's
// background is painted again for a few frames (black, and a black no eye tells from it).
let lastPlaced = '';
let repaintsLeft = 0;
function repaintAround() {
    if (!/Linux/.test(navigator.userAgent)) return;
    const idle = repaintsLeft <= 0;
    repaintsLeft = 8;
    if (!idle) return;
    const stage = $('stage');
    const again = () => {
        stage.style.backgroundColor = repaintsLeft % 2 ? 'rgb(0, 0, 1)' : 'rgb(0, 0, 0)';
        if (--repaintsLeft > 0) requestAnimationFrame(again);
        else stage.style.backgroundColor = '';
    };
    requestAnimationFrame(again);
}

// Places the picture (fitted or zoomed). Fitted, it is drawn at the screen's own pixels, scaled
// smoothly, larger or smaller than the video. Zoomed past 1:1, the canvas holds the video's pixels
// and is magnified, each one a sharp square (the native picture likewise: sendVideoRect's sharp).
// The text subtitles sit in the lower part of what is seen of it.
function layout() {
    const stage = $('stage');
    const { x, y, w, h, width, height } = placement();
    const canvas = host.canvas;
    canvas.style.left = `${x}px`;
    canvas.style.top = `${y}px`;
    canvas.style.width = `${w}px`;
    canvas.style.height = `${h}px`;
    const scale = window.devicePixelRatio || 1;
    const rows = videoRows();
    const magnified = !view.fit && rows > 0 && h * scale > rows + 0.5;  // zoomed past 1:1 only
    const pixels = magnified ? rows / (h * scale) : 1;  // canvas pixels per screen pixel
    const pixelWidth = Math.max(1, Math.round(w * scale * pixels));
    const pixelHeight = Math.max(1, Math.round(h * scale * pixels));
    canvas.classList.toggle('magnified', magnified);
    if (canvas.width !== pixelWidth || canvas.height !== pixelHeight) {
        canvas.width = pixelWidth;
        canvas.height = pixelHeight;
        host.renderer.draw();
    }
    stage.classList.toggle('pannable', !view.fit && (w > width + 0.5 || h > height + 0.5));
    document.body.classList.toggle('compact', width < 1100);  // (player.css: the controls' row drawn closer)
    sendVideoRect();
    const placed = `${x},${y},${w},${h}`;
    if (placed !== lastPlaced) {
        lastPlaced = placed;
        repaintAround();
    }
    const top = Math.max(0, y);
    const seen = Math.min(height, y + h) - top;  // the picture's rows in the window
    stage.style.setProperty('--subtitle-bottom', `${Math.round(height - (top + seen) + seen * 0.06)}px`);
    stage.style.setProperty('--subtitle-size', `${Math.max(14, Math.round(seen * 0.05))}px`);
}
new ResizeObserver(layout).observe($('stage'));

// Zooms to `zoom` (screen pixels per video pixel; null: fit), keeping the picture's point under
// (clientX, clientY) there (default: the window's centre). Shows the new zoom.
function setZoom(zoom, clientX, clientY) {
    if (!hasVideo()) return;
    const stage = $('stage').getBoundingClientRect();
    const before = placement();
    const px = clientX === undefined ? stage.width / 2 : clientX - stage.left;
    const py = clientY === undefined ? stage.height / 2 : clientY - stage.top;
    const u = (px - before.x) / before.w;  // the point under the cursor, across the picture
    const v = (py - before.y) / before.h;
    const fit = fitZoom();
    view.fit = zoom === null || Math.abs(zoom - fit) < 1e-6;
    if (!view.fit) {
        view.zoom = Math.min(zoomMost(), zoom);
        const h = (videoRows() * view.zoom) / (window.devicePixelRatio || 1);
        const w = h * state.aspect;
        view.cx = (stage.width / 2 - (px - u * w)) / w;
        view.cy = (stage.height / 2 - (py - v * h)) / h;
    }
    layout();
    toast(zoomText());
}

function zoomText() {
    if (view.fit) return 'Fit';
    const percent = Math.round(view.zoom * 100);
    return percent === 100 ? '1:1' : `Zoom ${percent}%`;
}

// The most it zooms: 800% (or 4× the fit), the picture no more than ZOOM_PIXELS_MAX across.
function zoomMost() {
    const rows = videoRows();
    return Math.min(Math.max(ZOOM_MAX, fitZoom() * 4), ZOOM_PIXELS_MAX / Math.max(rows, rows * state.aspect, 1));
}

// The current zoom, fitted or not.
const currentZoom = () => (view.fit ? fitZoom() : view.zoom);

// A wheel's notches on the picture: in and out by 2^(1/4) a notch (a touchpad's small deltas in
// proportion), stopping at the fit and at 1:1 on the way past; never smaller than both.
function zoomByWheel(event) {
    const pixels = event.deltaY * (event.deltaMode === 1 ? 33 : event.deltaMode === 2 ? 400 : 1);
    const from = currentZoom();
    let to = from * 2 ** (-pixels / 400);
    const fit = fitZoom();
    for (const stop of [1, fit]) {
        if ((from < stop - 1e-6 && to > stop) || (from > stop + 1e-6 && to < stop)) to = stop;
    }
    const least = Math.min(1, fit);
    if (to < least) to = least;
    if (Math.abs(to - from) < 1e-9) return;
    setZoom(Math.abs(to - fit) < 1e-6 ? null : to, event.clientX, event.clientY);
}

// The picture under (clientX, clientY), not the black beside it nor the controls over it.
function onPicture(event) {
    if (!hasVideo() || event.target.closest('button, input, .panel, #stats, #topbar, #controls')) return false;
    const r = host.canvas.getBoundingClientRect();
    return event.clientX >= r.left && event.clientX < r.right && event.clientY >= r.top && event.clientY < r.bottom;
}

// Where the native picture goes: the canvas, in the window's physical pixels; and sharp, zoomed past
// 1:1 (its pixels as sharp squares, as the canvas's), or smooth.
let lastVideoRect = '';
function sendVideoRect(force = false) {
    if (!state.config || !state.config.native) return;
    const r = host.canvas.getBoundingClientRect();
    const scale = window.devicePixelRatio || 1;
    const rect = { x: Math.round(r.left * scale), y: Math.round(r.top * scale), w: Math.round(r.width * scale), h: Math.round(r.height * scale),
                   sharp: host.canvas.classList.contains('magnified') };
    const key = `${rect.x},${rect.y},${rect.w},${rect.h},${rect.sharp}`;
    if (!force && key === lastVideoRect) return;
    lastVideoRect = key;
    app.emit('videoRect', rect);
}
window.addEventListener('resize', () => sendVideoRect());  // (another screen's scale, too)

function formatTime(seconds, fraction = false) {
    if (!Number.isFinite(seconds) || seconds < 0) seconds = 0;
    const s = Math.floor(seconds);
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const sec = String(s % 60).padStart(2, '0');
    const tail = fraction ? `.${String(Math.floor((seconds - s) * 1000)).padStart(3, '0')}` : '';
    return h > 0 ? `${h}:${String(m).padStart(2, '0')}:${sec}${tail}` : `${m}:${sec}${tail}`;
}

let shownTime = '';
let shownProgress = -1;
// A time as a timecode, as MLVRaw Lab shows it: HH:MM:SS:FF, FF the frame within its second at the
// picture's rate rounded (the frame being the one shown at that time); without pictures
// HH:MM:SS.mmm.
function timecode(seconds) {
    if (!Number.isFinite(seconds) || seconds < 0) seconds = 0;
    const p = (v) => String(v).padStart(2, '0');
    const hms = (total) => `${p(Math.floor(total / 3600))}:${p(Math.floor(total / 60) % 60)}:${p(total % 60)}`;
    const fps = state.info && state.info.video ? state.info.video.fps : 0;
    if (fps > 0) {
        const base = Math.max(1, Math.round(fps));
        const frame = Math.floor(seconds * fps + 1e-4);
        return `${hms(Math.floor(frame / base))}:${p(frame % base)}`;
    }
    const ms = Math.floor(seconds * 1000 + 1e-6);
    return `${hms(Math.floor(ms / 1000))}.${String(ms % 1000).padStart(3, '0')}`;
}

// The window fitted to the video's shape (src/main.cpp: fitWindow), once for each file and shape:
// so there are no bars beside or above the picture. It is then resized freely, the picture centred
// in it; W fits it again (`again`).
let fittedTo = '';
function fitWindow(again = false) {
    if (!state.info || !hasVideo()) return;
    const key = `${state.info.token}:${state.aspect.toFixed(4)}`;
    if (key === fittedTo && !again) return;
    fittedTo = key;
    app.native.fitWindow(state.aspect).catch(() => {});
}

function updateTime() {
    if (!state.info) return;
    const t = seekBar.dragging ? seekBar.time : currentTime();
    const text = timecode(t);
    if (text !== shownTime) {
        shownTime = text;
        $('current').textContent = text;
        $('seek').setAttribute('aria-valuenow', String(Math.floor(t)));
    }
    const end = duration();
    const progress = end > 0 ? Math.min(1, Math.max(0, t / end)) : 0;
    if (Math.abs(progress - shownProgress) > 0.0005) {
        shownProgress = progress;
        $('seek').style.setProperty('--progress', progress.toFixed(5));
    }
}

function updatePlayState() {
    const body = document.body;
    body.classList.toggle('playing', !!state.info && !state.paused);
    body.classList.toggle('ended', state.ended);
    const play = $('play');
    const label = state.ended ? 'Replay' : state.paused ? 'Play' : 'Pause';
    play.title = `${label} (Space)`;
    play.setAttribute('aria-label', label);
}

let toastTimer = 0;
function toast(text, isError = false, ms = 0) {
    const element = $('toast');
    element.textContent = text;
    element.classList.toggle('error', isError);
    element.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { element.hidden = true; }, ms || (isError ? 6000 : 1500));
}

// Each channel a row of METER_DOTS dots on the fader's scale, its level after the volume: 1.5 dB a
// dot from -36 dB; green up to -9 dB, then two dots each yellow (-9 to -6), amber (-6 to -3) and
// orange (-3 to 0); over 0 dB (the volume above 0 dB can take it there) five hot dots, lit as far
// as the level reaches (to +7.5 dB), and the last, the clip dot, lit by any sample over full scale
// and held a moment. The peak is held a moment too, as a white dot. The left channel
// above the fader, the right below.
const METER_COLOURS = { green: '#4cd97b', '-9': '#ffd60a', '-6': '#ffb21f', '-3': '#ff8a1f', hot: '#ff4d2e', clip: '#ff1f1f' };
const CLIP_HOLD_MS = 1500;
const meterPeaks = [0, 0];      // the held peak, in dots
const meterClipped = [0, 0];    // when each channel last went over full scale (performance.now())
function drawMeters() {
    const levels = hasAudio() && !state.paused ? audio.levels() : [0, 0];
    const now = performance.now();
    ['meter-left', 'meter-right'].forEach((id, channel) => {
        const canvas = $(id);
        const scale = window.devicePixelRatio || 1;
        const width = Math.round(canvas.clientWidth * scale);
        const height = Math.round(canvas.clientHeight * scale);
        if (!width || !height) return;
        if (canvas.width !== width || canvas.height !== height) {
            canvas.width = width;
            canvas.height = height;
        }
        const level = levels[channel] || 0;
        const db = level > 0 ? 20 * Math.log10(level) : -Infinity;
        if (level > 1) meterClipped[channel] = now;
        // How many of the scale's dots (the 15 under 0 dB, then the two hot ones) the level lights.
        // (A level right on a dot's top edge, -6.000 dB, say, lights up to that edge and no further.)
        const lit = Math.max(0, Math.min(METER_DOTS - 1, Math.ceil((db - METER_FLOOR) / METER_STEP - 0.01)));
        meterPeaks[channel] = Math.max(lit, meterPeaks[channel] - 0.05);
        const peakDot = Math.ceil(meterPeaks[channel]) - 1;
        const context = canvas.getContext('2d');
        context.clearRect(0, 0, width, height);
        const radius = height / 2;
        const pitch = width / METER_DOTS;
        for (let i = 0; i < METER_DOTS; i++) {
            let colour = 'rgba(255,255,255,0.18)';
            if (i === METER_DOTS - 1) {
                if (now - meterClipped[channel] < CLIP_HOLD_MS) colour = METER_COLOURS.clip;
            } else if (i < lit) {
                const under = METER_ZERO - i;  // dots from 0 dB down: 1 and 2 are -3 dB's, 3 and 4 -6's, 5 and 6 -9's
                colour = under <= 0 ? METER_COLOURS.hot : under <= 2 ? METER_COLOURS['-3'] : under <= 4 ? METER_COLOURS['-6']
                    : under <= 6 ? METER_COLOURS['-9'] : METER_COLOURS.green;
            } else if (i === peakDot && i < METER_ZERO) {
                colour = '#fff';
            }
            context.fillStyle = colour;
            context.beginPath();
            context.arc((i + 0.5) * pitch, radius, radius, 0, Math.PI * 2);
            context.fill();
        }
    });
}

// --- Controls that hide while playing, and with no file open -----------------------------------
// Moving the pointer shows them; they go again once it has rested, unless the file is paused.

let idleTimer = 0;
function wakeControls() {
    document.body.classList.remove('idle');
    clearTimeout(idleTimer);
    idleTimer = setTimeout(() => {
        const overControls = document.querySelector('#controls:hover');
        if ((!state.info || !state.paused) && !overControls && !seekBar.dragging && $('menu').hidden) {
            document.body.classList.add('idle');
        }
    }, 2500);
}
document.addEventListener('pointermove', wakeControls);
document.addEventListener('pointerdown', wakeControls);

// --- Seek bar ----------------------------------------------------------------------------------

const seekBar = {
    element: $('seek'),
    tooltip: document.querySelector('#seek .tooltip'),
    dragging: false,
    time: 0,
    lastSent: 0,
    timeAt(event) {
        const rect = this.element.getBoundingClientRect();
        const x = Math.min(1, Math.max(0, (event.clientX - rect.left) / rect.width));
        return x * duration();
    },
    showTooltip(event) {
        const rect = this.element.getBoundingClientRect();
        const x = Math.min(rect.width, Math.max(0, event.clientX - rect.left));
        this.tooltip.textContent = formatTime(this.timeAt(event));
        this.tooltip.style.left = `${Math.min(rect.width - 28, Math.max(28, x))}px`;
        this.tooltip.hidden = false;
    },
};
seekBar.element.addEventListener('pointermove', (event) => {
    if (duration() <= 0) return;
    seekBar.showTooltip(event);
    if (!seekBar.dragging) return;
    seekBar.time = seekBar.timeAt(event);
    // While dragging: keyframe seeks, a few a second, so the picture follows the pointer.
    const now = performance.now();
    if (now - seekBar.lastSent > 120) {
        seekBar.lastSent = now;
        seek(seekBar.time, false);
    }
});
seekBar.element.addEventListener('pointerleave', () => { if (!seekBar.dragging) seekBar.tooltip.hidden = true; });
seekBar.element.addEventListener('pointerdown', (event) => {
    if (event.button !== 0 || duration() <= 0) return;
    seekBar.element.setPointerCapture(event.pointerId);
    seekBar.dragging = true;
    seekBar.element.classList.add('dragging');
    seekBar.time = seekBar.timeAt(event);
    seekBar.lastSent = performance.now();
    seek(seekBar.time, false);
});
const endDrag = (event) => {
    if (!seekBar.dragging) return;
    seekBar.dragging = false;
    seekBar.element.classList.remove('dragging');
    seekBar.tooltip.hidden = true;
    seek(seekBar.timeAt(event), true);  // and the exact picture where it was let go
};
seekBar.element.addEventListener('pointerup', endDrag);
seekBar.element.addEventListener('pointercancel', endDrag);

// --- The settings menu -------------------------------------------------------------------------

function renderMenu() {
    const menu = $('menu');
    menu.replaceChildren();
    const section = (title) => {
        const h = document.createElement('h3');
        h.textContent = title;
        menu.append(h);
    };
    const button = (label, checked, action, className = 'item', disabled = false) => {
        const b = document.createElement('button');
        b.type = 'button';
        b.className = className;
        b.textContent = label;
        b.setAttribute('role', 'menuitemradio');
        b.setAttribute('aria-checked', String(!!checked));
        b.disabled = disabled;
        b.addEventListener('click', () => {
            action();
            setTimeout(renderMenu, 0);
        });
        return b;
    };

    const info = state.info;
    if (info) {
        section('Audio');
        if (!info.tracks.audio.length) menu.append(Object.assign(document.createElement('p'), { className: 'hint', textContent: 'None' }));
        for (const t of info.tracks.audio) {
            menu.append(button(trackLabel(t), t.index === info.audioTrack, () => selectTracks(t.index, currentSubtitle())));
        }
        section('Subtitles');
        menu.append(button('Off', info.subtitleTrack < 0, () => selectTracks(currentAudio(), -2)));
        for (const t of info.tracks.subtitles) {
            menu.append(button(trackLabel(t), t.index === info.subtitleTrack, () => selectTracks(currentAudio(), t.index)));
        }
        section('Save');
        menu.append(button('Save frame as PNG…   Ctrl+S', false, () => { closeMenu(); saveFrame(); }, 'item', !hasVideo()));
        menu.append(button('Export in–out range…   Ctrl+E', false, () => { closeMenu(); exportRange(); }, 'item',
                           !hasLoopRange() || state.exporting));
    }
    // Help: the heading itself opens the keys.
    const help = document.createElement('h3');
    const open = document.createElement('button');
    open.type = 'button';
    open.className = 'heading';
    open.id = 'menu-help';
    open.textContent = 'Help';
    open.title = 'The keys (?)';
    open.addEventListener('click', () => { closeMenu(); toggleKeys(true); });
    help.append(open);
    menu.append(help);
    // About, below Help: the about box.
    const about = document.createElement('h3');
    const aboutButton = document.createElement('button');
    aboutButton.type = 'button';
    aboutButton.className = 'heading';
    aboutButton.id = 'menu-about';
    aboutButton.textContent = 'About';
    aboutButton.title = 'About KAAPlay';
    aboutButton.addEventListener('click', () => { closeMenu(); showAbout(true); });
    about.append(aboutButton);
    menu.append(about);
}

// The about box: the version and what the player is made of, over the player (nothing dimmed).
// Closed by Esc or a click outside it.
function showAbout(on) {
    const box = $('about');
    if (on) {
        const c = state.config || {};
        $('about-version').textContent = `Version ${c.version || '?'}${c.build ? ` · ${c.build} build` : ''}`;
        const engine = c.webEngine || {};
        const rows = [
            ['Video', c.native ? `drawn natively: ${c.native}` : 'drawn by the page'],
            ['Page', host.kind === 'webgl' ? 'WebGL2 (subtitles, pictures decoded in software)' : 'the CPU (no WebGL2)'],
            ['Decoding', `FFmpeg ${c.ffmpeg || '?'} (LGPL)${c.hwdec ? `, hardware: ${c.hwdec}` : ''}`],
            ['Interface', `uniapi · ${engine.name || 'web engine'} ${engine.version || ''}`.trim()
                + (engine.variant ? ` (${engine.variant})` : '')],  // Linux: WebKitGTK's API, GTK 3 or 4
        ];
        const list = $('about-details');
        list.replaceChildren(...rows.flatMap(([term, text]) => [
            Object.assign(document.createElement('dt'), { textContent: term }),
            Object.assign(document.createElement('dd'), { textContent: text }),
        ]));
    }
    box.hidden = !on;
    if (on) box.focus();
}
document.addEventListener('pointerdown', (event) => {
    if (!$('about').hidden && !$('about').contains(event.target)) showAbout(false);
    if (!$('keys').hidden && !$('keys').contains(event.target)) toggleKeys(false);
}, true);

function openMenu() {
    renderMenu();
    $('menu').hidden = false;
    $('menu-button').setAttribute('aria-expanded', 'true');
    wakeControls();
}

function closeMenu() {
    $('menu').hidden = true;
    $('menu-button').setAttribute('aria-expanded', 'false');
}

$('menu-button').addEventListener('click', (event) => {
    event.stopPropagation();
    if ($('menu').hidden) openMenu();
    else closeMenu();
});
document.addEventListener('pointerdown', (event) => {
    if (!$('menu').hidden && !event.target.closest('#menu, #menu-button')) closeMenu();
});

// The keys, as the about box: closed by Esc or a click outside it.
function toggleKeys(on = $('keys').hidden) { $('keys').hidden = !on; }

// --- Buttons, the picture, the keyboard --------------------------------------------------------

$('play').addEventListener('click', togglePause);
$('frame-back').addEventListener('click', () => step(-1));
$('frame-forward').addEventListener('click', () => step(1));
$('previous-clip').addEventListener('click', () => openNeighbour(-1));
$('next-clip').addEventListener('click', () => openNeighbour(1));
$('mark-in').addEventListener('click', (event) => (event.altKey ? clearLoopPoint('in') : setLoopPoint('in')));
$('mark-out').addEventListener('click', (event) => (event.altKey ? clearLoopPoint('out') : setLoopPoint('out')));
// A double-click on either clears the range (its first click set the point: it goes too).
for (const id of ['mark-in', 'mark-out']) {
    $(id).addEventListener('dblclick', (event) => {
        if (event.altKey) return;
        clearLoop();
        toast('In and out cleared');
    });
}
$('repeat').addEventListener('click', toggleRepeat);
$('open').addEventListener('click', () => openFile());
$('fullscreen').addEventListener('click', () => toggleFullscreen());
$('mute').addEventListener('click', () => setVolume(volumeOff(state.volume) ? 0 : state.volume, !state.muted));
$('volume').addEventListener('input', (event) => setVolume(Number(event.target.value), false));
// A double-click on the knob puts it back to 0 dB (on the track, clicks move it as usual).
$('volume').addEventListener('dblclick', (event) => {
    const slider = event.currentTarget;
    const fraction = (Number(slider.value) - Number(slider.min)) / (Number(slider.max) - Number(slider.min));
    const knob = 4.5 + fraction * (slider.clientWidth - 9);  // its centre (player.css: 9 px knob)
    if (Math.abs(event.offsetX - knob) > 7) return;
    setVolume(0, false);
    toast(volumeText(0));
});
$('info').addEventListener('click', () => toggleStats());

// A click on the picture plays or pauses; a double click toggles full screen instead. A drag that
// panned the picture is neither.
let clickTimer = 0;
let panned = false;
$('stage').addEventListener('click', (event) => {
    if (panned) { panned = false; return; }
    if (event.target.closest('button, .panel') || !state.info) return;
    clearTimeout(clickTimer);
    clickTimer = setTimeout(togglePause, 220);
});
$('stage').addEventListener('dblclick', (event) => {
    if (event.target.closest('button, .panel')) return;
    clearTimeout(clickTimer);
    toggleFullscreen();
});
// The wheel on the picture zooms it, around the cursor; elsewhere (the black beside it, no video)
// it sets the volume.
$('stage').addEventListener('wheel', (event) => {
    if (!state.info) return;
    if (onPicture(event)) {
        event.preventDefault();
        zoomByWheel(event);
        return;
    }
    if (event.target.closest('.panel')) return;
    setVolume(state.volume - Math.sign(event.deltaY) * VOLUME_STEP, false);
    toast(volumeText(state.volume));
}, { passive: false });
// A right click on the picture: fitted to 1:1 (the clicked point stays under the cursor), anything
// else back to fitted. No context menu. (The window itself is left as it is: W fits it.)
$('stage').addEventListener('contextmenu', (event) => {
    if (!hasVideo() || event.target.closest('.panel')) return;
    event.preventDefault();
    if (!onPicture(event)) return;
    setZoom(view.fit ? 1 : null, event.clientX, event.clientY);
});
// A picture larger than the window is dragged around (the hand cursor; the closed hand while
// dragging). A move of a few pixels makes it a drag, not a click. (Listened to on the stage: the
// renderer host may put a new canvas in the old one's place.)
{
    let drag = null;
    const stage = $('stage');
    stage.addEventListener('pointerdown', (event) => {
        if (event.button !== 0 || event.target !== host.canvas || !stage.classList.contains('pannable')) return;
        const place = placement();
        drag = { id: event.pointerId, x: event.clientX, y: event.clientY, px: place.x, py: place.y, moved: false };
        host.canvas.setPointerCapture(event.pointerId);
    });
    stage.addEventListener('pointermove', (event) => {
        if (!drag || event.pointerId !== drag.id) return;
        const dx = event.clientX - drag.x;
        const dy = event.clientY - drag.y;
        if (!drag.moved && Math.hypot(dx, dy) < 4) return;
        if (!drag.moved) {
            drag.moved = true;
            stage.classList.add('panning');
        }
        const place = placement();
        view.cx = (place.width / 2 - (drag.px + dx)) / place.w;
        view.cy = (place.height / 2 - (drag.py + dy)) / place.h;
        layout();
    });
    const end = (event) => {
        if (!drag || event.pointerId !== drag.id) return;
        if (drag.moved) {
            panned = true;  // (the click that follows the drag is not one; none may follow)
            setTimeout(() => { panned = false; }, 0);
        }
        drag = null;
        stage.classList.remove('panning');
    };
    stage.addEventListener('pointerup', end);
    stage.addEventListener('pointercancel', end);
}

// Dropped files are opened by C++ (it gets their paths); the page only keeps the browser from
// trying to show them itself.
document.addEventListener('dragover', (event) => event.preventDefault());
document.addEventListener('drop', (event) => event.preventDefault());

// No button or control ever has the focus: the keys are the player's own (Space plays, the arrows
// seek and set the volume), and a control that had it would take them for itself (Space pressing
// the button clicked last, the arrows moving the fader). Tab selects nothing, and a control that
// a click would focus gives the focus up at once (a drag on the fader goes on without it). The
// About box alone keeps it: a dialog, with nothing in it to press.
document.addEventListener('focusin', (event) => {
    if (event.target !== $('about') && event.target instanceof HTMLElement) event.target.blur();
});

document.addEventListener('keydown', (event) => {
    if (event.key === 'Tab') { event.preventDefault(); return; }
    if (event.target instanceof HTMLInputElement && event.target.type !== 'range') return;
    if (event.altKey || event.metaKey) return;
    const key = event.key;
    const handled = () => {
        event.preventDefault();
        wakeControls();
    };
    if (event.ctrlKey) {
        const k = key.toLowerCase();
        if (k === 'o') { handled(); openFile(); }
        else if (k === 's') { handled(); saveFrame(); }
        else if (k === 'e') { handled(); exportRange(); }
        return;
    }
    switch (key) {
        case ' ': case 'k': case 'K': case 'MediaPlayPause': handled(); togglePause(); break;
        case 'ArrowLeft': handled(); seekBy(event.shiftKey ? -1 : -5); break;
        case 'ArrowRight': handled(); seekBy(event.shiftKey ? 1 : 5); break;
        case 'j': case 'J': handled(); seekBy(-10); break;
        case 'l': case 'L': handled(); seekBy(10); break;
        case ',': case '<': handled(); step(-1); break;
        case '.': case '>': handled(); step(1); break;
        case '-': case '_': handled(); stepSpeed(-1); break;
        case '=': case '+': handled(); stepSpeed(1); break;
        case 'Backspace': handled(); setSpeed(1); break;
        case '[': handled(); setLoopPoint('in'); break;
        case ']': handled(); setLoopPoint('out'); break;
        case '\\': handled(); clearLoop(); toast('In and out cleared'); break;
        case 'r': case 'R': handled(); toggleRepeat(); break;
        case 'w': case 'W': handled(); fitWindow(true); break;  // the window in the video's shape again
        case 'n': case 'N': case 'MediaTrackNext': handled(); openNeighbour(1); break;
        case 'p': case 'P': case 'MediaTrackPrevious': handled(); openNeighbour(-1); break;
        case 'a': case 'A': handled(); cycleAudio(); break;
        case 'c': case 'C': handled(); cycleSubtitles(); break;
        case 'ArrowUp': handled(); setVolume(state.volume + VOLUME_STEP, false); toast(volumeText(state.volume)); break;
        case 'ArrowDown': handled(); setVolume(state.volume - VOLUME_STEP, false); toast(volumeText(state.volume)); break;
        case 'm': case 'M': handled(); setVolume(volumeOff(state.volume) ? 0 : state.volume, !state.muted); toast(state.muted ? 'Muted' : 'Sound on'); break;
        case 'f': case 'F': handled(); toggleFullscreen(); break;
        case 'Escape':
            if (!$('menu').hidden) { handled(); closeMenu(); }
            else if (!$('keys').hidden) { handled(); toggleKeys(false); }
            else if (!$('about').hidden) { handled(); showAbout(false); }
            else if (state.fullscreen) { handled(); toggleFullscreen(false); }
            break;
        case 'o': case 'O': handled(); openFile(); break;
        case 'i': case 'I': handled(); toggleStats(); break;
        case '?': handled(); toggleKeys(); break;
        case 'Home': handled(); seek(0, true); break;
        case 'End': handled(); seek(duration() - 1, true); break;
        default:
            if (/^[0-9]$/.test(key) && state.info) { handled(); seek(duration() * Number(key) / 10, true); }
    }
});

// --- Info overlay ------------------------------------------------------------------------------

let statsTimer = 0;
function toggleStats(on = $('stats').hidden) {
    $('stats').hidden = !on;
    $('info').classList.toggle('on', on);
    clearInterval(statsTimer);
    if (on) {
        renderStats();
        statsTimer = setInterval(renderStats, 500);
    }
}

let lastDrawn = 0;
let lastStatsAt = performance.now();
let nativeStats = { late: 0, hidden: 0 };
function renderStats() {
    app.native.stats().then((s) => { nativeStats = s; }).catch(() => {});
    const now = performance.now();
    const fps = ((state.stats.drawn - lastDrawn) * 1000) / (now - lastStatsAt);
    lastDrawn = state.stats.drawn;
    lastStatsAt = now;
    const info = state.info;
    const lines = [];
    if (!info) {
        lines.push('No file open');
    } else {
        lines.push(info.name, `${info.container}`);
        if (info.video) {
            const v = info.video;
            lines.push('',
                `Video   ${v.codec} ${v.width}×${v.height} @ ${v.fps.toFixed(3)} fps`,
                `        ${v.pixelFormat} → ${v.outputFormat}`,
                `Decoder ${state.stats.hw ? `hardware (${v.hardware})` : 'software'}`,
                `Drawn   ${fps.toFixed(1)} fps · ${state.stats.dropped} skipped · ${state.frames.length} waiting`,
                `        ${nativeStats.late} too late to send · ${nativeStats.hidden} not sent while hidden`);
            if (nativeStats.native && nativeStats.native.kept) {
                const n = nativeStats.native;
                lines.push(`Native  ${n.presented} drawn under the page · ${n.held} held on the GPU · ${n.errors} errors`);
            }
        }
        if (info.audio) {
            const a = info.audio;
            lines.push('',
                `Audio   ${a.codec} ${a.sampleRate} Hz · ${a.channels} ch → ${a.outputRate} Hz stereo`,
                `Output  ${(audio.latency() * 1000).toFixed(0)} ms latency · ${audio.queuedChunks()} chunks queued`);
        }
        if (info.subtitle) lines.push('', `Subs    ${info.subtitle.codec} (${info.subtitle.bitmap ? 'bitmap' : 'text'})`);
        lines.push('',
            `Clock   ${currentTime().toFixed(3)} s (${hasAudio() ? 'audio' : 'wall'}) · ${formatSpeed(state.speed)}`);
    }
    lines.push(`Frames  ${app.capabilities && app.capabilities.sharedMemory ? 'shared memory' : 'fetch'} · refresh ${(1000 / state.stats.frameMs).toFixed(0)} Hz`,
               `Draw    ${state.lastMeta && state.lastMeta.native ? `native: ${state.config.native}`
                   : host.kind === 'webgl' ? 'GPU (WebGL2)' : 'CPU'}`);
    $('stats').textContent = lines.join('\n');
}

placeFader();
new ResizeObserver(placeFader).observe($('volume'));
updatePlayState();
updateRangeButtons();
updateFrameButtons();
updateNeighbours();
layout();

// For the developer tools (--devtools, F12) and the self-test: the player's insides.
window.kaaplay = {
    app, state, audio, host, subtitles,
    seek, step, setPaused, setSpeed, selectTracks, cycleAudio, cycleSubtitles, setLoopPoint, clearLoop,
    toggleRepeat, saveFrame, exportRange, openFile, openNeighbour, neighbours, clockNow, currentTime, refreshPicture, setVolume,
};
