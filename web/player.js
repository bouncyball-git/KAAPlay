// KAAPlay's page: shows C++'s pictures at their time and plays its sound.
//
// C++ (src/player.cpp) decodes ahead and publishes into two uniapi streams:
//   "video"  one YUV picture a slot, meta {s, pts, w, h, ...}   (renderer.js draws them)
//   "audio"  stereo float chunks, meta {s, pts, n}              (audio.js plays them)
// Holding a slot (a pending promise) is what keeps C++ from running further ahead.
//
// The sound is the clock: each display refresh shows the latest picture whose time has come.
// Without sound, a wall clock starts at the first picture. Every item carries a serial (`s`); a
// new file or a seek starts a new one, and whatever carries an older serial is dropped.

import { AudioOutput } from './audio.js';
import { Renderer } from './renderer.js';

const app = uniapi.connect({ page: 'player' });
const $ = (id) => document.getElementById(id);

const canvas = $('video');
const renderer = new Renderer(canvas);
const audio = new AudioOutput();

const state = {
    serial: 0,
    info: null,              // the open file, from "opened"
    paused: false,
    ended: false,
    eofSerial: -1,
    startTime: 0,            // where the current serial starts
    pendingTarget: 0,        // the latest seek asked for (its serial may not be known yet)
    frames: [],              // pictures waiting for their time: {pts, bytes, meta, release}
    drawnSerial: -1,         // a picture of the current serial has been drawn
    lastPts: 0,
    aspect: 16 / 9,
    wall: { pts: 0, at: 0, running: false },
    endingSince: 0,
    fullscreen: false,
    volume: Number(localStorage.getItem('kaaplay.volume') ?? 1),
    muted: localStorage.getItem('kaaplay.muted') === '1',
    stats: { drawn: 0, dropped: 0, hw: false, frameMs: 1000 / 60, lastTick: 0 },
};

const hasAudio = () => !!(state.info && state.info.audio);
const hasVideo = () => !!(state.info && state.info.video);
const duration = () => (state.info && state.info.duration) || 0;

// --- Streams and events from C++ (registered at once, before the page connects) ---------------

// A new serial: what belongs to the old one goes.
function startSerial(serial, start) {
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
    updatePlayState();
}

app.stream('video', (bytes, meta) => {
    if (meta.s < state.serial) return undefined;  // stale: the slot goes straight back
    if (meta.s > state.serial) startSerial(meta.s, state.pendingTarget);
    return new Promise((resolve) => state.frames.push({ pts: meta.pts, bytes, meta, release: resolve }));
});

app.stream('audio', (bytes, meta) => {
    if (meta.s < state.serial) return undefined;
    if (meta.s > state.serial) startSerial(meta.s, state.pendingTarget);
    return audio.push(bytes, meta);
});

app.on('opened', (info) => {
    state.info = info;
    state.pendingTarget = 0;
    startSerial(info.s, 0);
    state.eofSerial = -1;
    state.lastPts = 0;
    state.stats.drawn = 0;
    state.stats.dropped = 0;
    state.stats.hw = false;
    renderer.clear();
    if (info.video) {
        const { width, height } = info.video;
        state.aspect = width / height;
    }
    document.body.classList.remove('empty');
    document.body.classList.toggle('audio', !info.video);
    $('audio-only').hidden = !!info.video;
    $('audio-name').textContent = info.name;
    $('audio-details').textContent = info.audio
        ? `${info.audio.codec} · ${info.audio.sampleRate / 1000} kHz · ${info.audio.channels} ch` : '';
    $('title').textContent = info.name;
    $('duration').textContent = formatTime(info.duration);
    $('seek').classList.toggle('disabled', !(info.duration > 0 && info.seekable));
    $('seek').setAttribute('aria-valuemax', String(Math.round(info.duration || 0)));
    layout();
    setPaused(false);
    wakeControls();
});

app.on('eof', ({ s }) => { state.eofSerial = s; });

app.on('error', ({ message, name }) => {
    toast(name ? `Can't play ${name}: ${message}` : message, true);
});

app.on('closed', () => {
    state.info = null;
    for (const frame of state.frames) frame.release();
    state.frames = [];
    renderer.clear();
    document.body.classList.add('empty');
    document.body.classList.remove('audio', 'playing', 'ended');
    $('audio-only').hidden = true;
    $('title').textContent = '';
});

// Tell C++ what this page can do; it opens a file given on the command line once it knows.
app.ready.then(async () => {
    await audio.ready.catch(() => {});
    state.config = await app.native.configure({ sampleRate: audio.sampleRate, norm16: !!renderer.norm16 });
});

// --- The clock and the picture loop ------------------------------------------------------------

function clockNow() {
    if (hasAudio()) return audio.time();  // null until the sound of this serial has started
    const wall = state.wall;
    return wall.running ? wall.pts + (performance.now() - wall.at) / 1000 : wall.pts;
}

function tick(now) {
    const stats = state.stats;
    if (stats.lastTick) stats.frameMs += ((now - stats.lastTick) - stats.frameMs) * 0.05;
    stats.lastTick = now;

    const frames = state.frames;
    let pick = null;
    if (state.drawnSerial !== state.serial) {
        // The first picture after opening or seeking shows at once, even paused.
        pick = frames.shift() || null;
        if (pick && !hasAudio()) state.wall = { pts: pick.pts, at: now, running: !state.paused };
    } else {
        const t = clockNow();
        if (t !== null) {
            // The latest picture due by the middle of the coming refresh; older ones are skipped.
            const due = t + Math.min(stats.frameMs, 50) / 2000;
            while (frames.length && frames[0].pts <= due) {
                if (pick) {
                    pick.release();
                    stats.dropped++;
                }
                pick = frames.shift();
            }
        }
    }
    if (pick) {
        try {
            renderer.upload(pick.bytes, pick.meta);
        } finally {
            pick.release();
        }
        if (Math.abs(pick.meta.aspect - state.aspect) > 0.001) {
            state.aspect = pick.meta.aspect;
            layout();
        }
        renderer.draw();
        state.drawnSerial = pick.meta.s;
        state.lastPts = pick.pts;
        stats.drawn++;
        stats.hw = pick.meta.hw;
    }

    checkEnded(now);
    updateTime();
}

function checkEnded(now) {
    if (!state.info || state.ended || state.eofSerial !== state.serial) {
        state.endingSince = 0;
        return;
    }
    const done = state.frames.length === 0 && (!hasAudio() || audio.drained());
    if (!done) {
        state.endingSince = 0;
    } else if (!state.endingSince) {
        state.endingSince = now;
    } else if (now - state.endingSince > 150) {
        state.ended = true;
        state.paused = true;
        audio.pause();
        updatePlayState();
        wakeControls();
    }
}

function loop(now) {
    tick(now);
    requestAnimationFrame(loop);
}
requestAnimationFrame(loop);
// A hidden or minimised window gets no animation frames; keep time (and the sound) going.
setInterval(() => {
    const now = performance.now();
    if (now - state.stats.lastTick > 200) tick(now);
}, 100);

// --- Playback control --------------------------------------------------------------------------

function currentTime() {
    if (!state.info) return 0;
    const t = clockNow();
    if (t !== null) return t;
    return state.drawnSerial === state.serial ? state.lastPts : state.startTime;
}

function setPaused(paused) {
    if (!state.info) return;
    if (!paused && state.ended) {
        state.ended = false;
        seek(0, true);
    }
    const now = performance.now();
    if (!hasAudio()) {
        const pts = clockNow();
        state.wall = { pts, at: now, running: !paused && state.drawnSerial === state.serial };
    }
    state.paused = paused;
    if (paused) audio.pause();
    else audio.play();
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
    const serial = await app.native.seek(target, exact);
    if (serial) startSerial(serial, target);
    if (!state.paused) audio.play();
}

const seekBy = (delta) => seek(currentTime() + delta, true);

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

function setVolume(volume, muted = state.muted) {
    state.volume = Math.min(1, Math.max(0, volume));
    state.muted = muted;
    audio.setVolume(state.volume, state.muted);
    localStorage.setItem('kaaplay.volume', String(state.volume));
    localStorage.setItem('kaaplay.muted', state.muted ? '1' : '0');
    const slider = $('volume');
    slider.value = String(state.muted ? 0 : state.volume);
    slider.style.setProperty('--level', `${(state.muted ? 0 : state.volume) * 100}%`);
    const mute = $('mute');
    mute.classList.toggle('muted', state.muted || state.volume === 0);
    mute.classList.toggle('low', state.volume < 0.5);
    mute.title = state.muted ? 'Unmute (M)' : 'Mute (M)';
}

// --- Layout and display ------------------------------------------------------------------------

// Fits the picture into the window at its aspect ratio, drawn at the screen's own pixels.
function layout() {
    const stage = $('stage');
    const width = stage.clientWidth;
    const height = stage.clientHeight;
    let w = width;
    let h = width / state.aspect;
    if (h > height) {
        h = height;
        w = height * state.aspect;
    }
    canvas.style.width = `${w}px`;
    canvas.style.height = `${h}px`;
    const scale = window.devicePixelRatio || 1;
    const pixelWidth = Math.max(1, Math.round(w * scale));
    const pixelHeight = Math.max(1, Math.round(h * scale));
    if (canvas.width !== pixelWidth || canvas.height !== pixelHeight) {
        canvas.width = pixelWidth;
        canvas.height = pixelHeight;
        renderer.draw();
    }
}
new ResizeObserver(layout).observe($('stage'));

function formatTime(seconds) {
    if (!Number.isFinite(seconds) || seconds < 0) seconds = 0;
    const s = Math.floor(seconds);
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const sec = String(s % 60).padStart(2, '0');
    return h > 0 ? `${h}:${String(m).padStart(2, '0')}:${sec}` : `${m}:${sec}`;
}

let shownSecond = -1;
let shownProgress = -1;
function updateTime() {
    if (!state.info) return;
    const t = seekBar.dragging ? seekBar.time : currentTime();
    const second = Math.floor(t);
    if (second !== shownSecond) {
        shownSecond = second;
        $('current').textContent = formatTime(t);
        $('seek').setAttribute('aria-valuenow', String(second));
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
function toast(text, isError = false) {
    const element = $('toast');
    element.textContent = text;
    element.classList.toggle('error', isError);
    element.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { element.hidden = true; }, isError ? 6000 : 1500);
}

// --- Controls that hide while playing ----------------------------------------------------------

let idleTimer = 0;
function wakeControls() {
    document.body.classList.remove('idle');
    clearTimeout(idleTimer);
    idleTimer = setTimeout(() => {
        const overControls = document.querySelector('#controls:hover');
        if (state.info && !state.paused && !overControls && !seekBar.dragging) document.body.classList.add('idle');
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

// --- Buttons, the picture, the keyboard --------------------------------------------------------

$('play').addEventListener('click', togglePause);
$('back').addEventListener('click', () => seekBy(-10));
$('forward').addEventListener('click', () => seekBy(10));
$('open').addEventListener('click', () => openFile());
$('welcome-open').addEventListener('click', () => openFile());
$('fullscreen').addEventListener('click', () => toggleFullscreen());
$('mute').addEventListener('click', () => setVolume(state.volume || 1, !state.muted));
$('volume').addEventListener('input', (event) => setVolume(Number(event.target.value), false));
$('info').addEventListener('click', () => toggleStats());

// A click on the picture plays or pauses; a double click toggles full screen instead.
let clickTimer = 0;
$('stage').addEventListener('click', (event) => {
    if (event.target.closest('button') || !state.info) return;
    clearTimeout(clickTimer);
    clickTimer = setTimeout(togglePause, 220);
});
$('stage').addEventListener('dblclick', (event) => {
    if (event.target.closest('button')) return;
    clearTimeout(clickTimer);
    toggleFullscreen();
});
$('stage').addEventListener('wheel', (event) => {
    if (!state.info) return;
    setVolume(state.volume - Math.sign(event.deltaY) * 0.05, false);
    toast(`Volume ${Math.round(state.volume * 100)}%`);
}, { passive: true });

// Dropped files are opened by C++ (it gets their paths); the page only keeps the browser from
// trying to show them itself.
document.addEventListener('dragover', (event) => event.preventDefault());
document.addEventListener('drop', (event) => event.preventDefault());

document.addEventListener('keydown', (event) => {
    if (event.target instanceof HTMLInputElement && event.target.type !== 'range') return;
    if (event.altKey || event.metaKey) return;
    const key = event.key;
    const handled = () => {
        event.preventDefault();
        wakeControls();
    };
    if (event.ctrlKey) {
        if (key.toLowerCase() === 'o') { handled(); openFile(); }
        return;
    }
    switch (key) {
        case ' ': case 'k': case 'K': case 'MediaPlayPause': handled(); togglePause(); break;
        case 'ArrowLeft': handled(); seekBy(event.shiftKey ? -1 : -5); break;
        case 'ArrowRight': handled(); seekBy(event.shiftKey ? 1 : 5); break;
        case 'j': case 'J': handled(); seekBy(-10); break;
        case 'l': case 'L': handled(); seekBy(10); break;
        case 'ArrowUp': handled(); setVolume(state.volume + 0.05, false); toast(`Volume ${Math.round(state.volume * 100)}%`); break;
        case 'ArrowDown': handled(); setVolume(state.volume - 0.05, false); toast(`Volume ${Math.round(state.volume * 100)}%`); break;
        case 'm': case 'M': handled(); setVolume(state.volume || 1, !state.muted); toast(state.muted ? 'Muted' : 'Sound on'); break;
        case 'f': case 'F': handled(); toggleFullscreen(); break;
        case 'Escape': if (state.fullscreen) { handled(); toggleFullscreen(false); } break;
        case 'o': case 'O': handled(); openFile(); break;
        case 'i': case 'I': handled(); toggleStats(); break;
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
function renderStats() {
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
                `Drawn   ${fps.toFixed(1)} fps · ${state.stats.dropped} skipped · ${state.frames.length} waiting`);
        }
        if (info.audio) {
            const a = info.audio;
            lines.push('',
                `Audio   ${a.codec} ${a.sampleRate} Hz · ${a.channels} ch → ${a.outputRate} Hz stereo`,
                `Output  ${(audio.latency() * 1000).toFixed(0)} ms latency · ${audio.queuedChunks()} chunks queued`);
        }
        lines.push('',
            `Clock   ${currentTime().toFixed(3)} s (${hasAudio() ? 'audio' : 'wall'})`);
    }
    lines.push(`Frames  ${app.capabilities && app.capabilities.sharedMemory ? 'shared memory' : 'fetch'} · refresh ${(1000 / state.stats.frameMs).toFixed(0)} Hz`);
    $('stats').textContent = lines.join('\n');
}

setVolume(state.volume, state.muted);
updatePlayState();
layout();

// For the developer tools (--devtools, F12): the player's insides.
window.kaaplay = { app, state, audio, renderer, seek, setPaused, clockNow };
