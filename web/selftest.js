// #file TESTS
// The self-test: KAAPlay --selftest=<folder> (development builds). C++ makes the test clips
// (src/testing.cpp) and this page plays them through everything the player does, checking each
// step by what it measures: the picture's pixels against FFmpeg's own conversion, the frame's
// number read back from the picture, the clock against the pictures shown, the files written.
// Silent throughout. The report goes to <folder>/report.json and summary.txt; the program's
// exit code is 0 when every step passed.

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

class Failure extends Error {
    constructor(message, details) {
        super(message);
        this.details = details;
    }
}

function check(condition, message, details) {
    if (!condition) throw new Failure(message, details);
}

async function waitFor(predicate, ms, what) {
    const start = performance.now();
    while (!predicate()) {
        if (performance.now() - start > ms) throw new Failure(`timed out after ${ms} ms waiting for ${what}`);
        await sleep(5);
    }
    return performance.now() - start;
}

const round = (value, digits = 2) => Number(value.toFixed(digits));

export async function runSelfTest(k, config) {
    const { app, state } = k;
    const clips = config.clips;
    const steps = [];
    const report = { version: state.config.version, folder: config.folder, steps, renderer: k.host.kind };
    const hasAudio = () => !!(state.info && state.info.audio);

    async function step(name, run) {
        const start = performance.now();
        try {
            const details = await run();
            steps.push({ name, ok: true, ms: Math.round(performance.now() - start), details: details ?? null });
        } catch (err) {
            steps.push({ name, ok: false, ms: Math.round(performance.now() - start), error: String(err.message || err),
                         details: err.details ?? null });
        }
    }

    // --- Helpers ---

    async function open(name) {
        const path = clips[name];
        const before = state.info ? state.info.token : null;
        await k.openFile(path);
        await waitFor(() => state.info && state.info.path === path && state.info.token !== before, 8000, `${name} to open`);
        if (state.info.video) await waitFor(() => state.drawnSerial === state.serial, 4000, `${name}'s first picture`);
        return state.info;
    }

    async function seekExact(seconds) {
        await k.seek(seconds, true);
        await waitFor(() => state.drawnSerial === state.serial, 4000, `the picture at ${seconds} s`);
        await sleep(30);
    }

    async function pause() {
        k.setPaused(true);
        await sleep(60);
    }

    // The picture shown, RGBA rows bottom first. A native one (C++ draws it under the page) is
    // read back from C++, drawn by the same video processor as on screen, with the canvas's
    // subtitle layer over it.
    async function readback() {
        const { w, h, native } = state.lastMeta;
        const pixels = new Uint8Array(w * h * 4);
        k.host.renderer.readback(w, h, pixels);
        if (!native) return { w, h, pixels };
        const still = await app.native.testNativeStill(w, h);
        check(still, 'no native picture to read back');
        const rgba = still.rgba;
        for (let y = 0; y < h; y++) {
            for (let x = 0; x < w; x++) {
                const o = ((h - 1 - y) * w + x) * 4;
                const n = (y * w + x) * 4;
                const a = pixels[o + 3];
                for (let c = 0; c < 3; c++) pixels[o + c] = Math.min(255, pixels[o + c] + Math.round((rgba[n + c] * (255 - a)) / 255));
                pixels[o + 3] = 255;
            }
        }
        return { w, h, pixels };
    }

    // Files opened inside fn() are drawn by the page (WebGL or the CPU), not natively.
    async function withWebOutput(fn) {
        if (!state.config.native) return fn();
        await app.native.testVideoOutput(false);
        try {
            return await fn();
        } finally {
            await app.native.testVideoOutput(true);
        }
    }

    // The frame's number from the picture's 12 blocks (rows are bottom first in a readback).
    function frameNumber({ w, h, pixels }) {
        const cell = Math.max(4, Math.round((32 * w) / 1280));
        const y = h - 1 - Math.round((h * 436) / 720);
        let n = 0;
        for (let bit = 0; bit < 12; bit++) {
            const x = bit * cell + (cell >> 1);
            const o = (y * w + x) * 4;
            const luma = 0.2126 * pixels[o] + 0.7152 * pixels[o + 1] + 0.0722 * pixels[o + 2];
            if (luma > 128) n |= 1 << bit;
        }
        return n;
    }

    // The picture shown against FFmpeg's conversion of the same one: the mean difference over every
    // pixel, and over flat areas only (where chroma upsampling and filtering can't differ).
    async function compareWithFFmpeg(path, seconds, label) {
        const ref = await app.native.testReference(path, seconds);
        check(!ref.error, `FFmpeg couldn't decode the reference: ${ref.error}`);
        check(Math.abs(ref.pts - state.lastPts) < 0.002, 'the page shows another picture than FFmpeg decoded',
              { page: state.lastPts, ffmpeg: ref.pts });
        const { w, h, pixels } = await readback();
        check(w === ref.w && h === ref.h, 'sizes differ', { page: [w, h], ffmpeg: [ref.w, ref.h] });
        const rgb = ref.rgb;
        let sum = 0;
        let flatSum = 0;
        let flatCount = 0;
        let max = 0;
        const histogram = new Uint32Array(256);
        for (let y = 0; y < h; y++) {
            const row = h - 1 - y;  // readback rows are bottom first
            for (let x = 0; x < w; x++) {
                const o = (row * w + x) * 4;
                const r = (y * w + x) * 3;
                let d = 0;
                for (let c = 0; c < 3; c++) d = Math.max(d, Math.abs(pixels[o + c] - rgb[r + c]));
                sum += d;
                histogram[d]++;
                if (d > max) max = d;
                // flat: the reference's neighbours 2 pixels around are within 2 of it
                if (x >= 2 && y >= 2 && x < w - 2 && y < h - 2) {
                    let flat = true;
                    for (const [dx, dy] of [[-2, 0], [2, 0], [0, -2], [0, 2]]) {
                        const n = ((y + dy) * w + x + dx) * 3;
                        for (let c = 0; c < 3 && flat; c++) flat = Math.abs(rgb[n + c] - rgb[r + c]) <= 2;
                    }
                    if (flat) {
                        flatSum += d;
                        flatCount++;
                    }
                }
            }
        }
        let p99 = 0;
        for (let seen = 0, target = w * h * 0.99; p99 < 255 && seen + histogram[p99] < target; p99++) seen += histogram[p99];
        const result = { label, mean: round(sum / (w * h), 3), flatMean: round(flatSum / Math.max(1, flatCount), 3), p99, max,
                         frame: frameNumber({ w, h, pixels }) };
        check(result.flatMean < 2 && result.mean < 4 && p99 <= 16, `${label}: the picture differs from FFmpeg's`, result);
        return result;
    }

    // Audio clock minus the shown picture's time, at each picture shown, for `ms`.
    async function measureSync(ms) {
        const samples = [];
        const start = performance.now();
        let drawn = state.stats.drawn;
        const dropped = state.stats.dropped;
        const clock0 = k.clockNow();
        while (performance.now() - start < ms) {
            await new Promise((resolve) => requestAnimationFrame(resolve));
            const t = k.clockNow();
            if (state.stats.drawn !== drawn && t !== null) {
                drawn = state.stats.drawn;
                samples.push(t - state.lastPts);
            }
        }
        const seconds = (performance.now() - start) / 1000;
        const avg = samples.reduce((a, b) => a + b, 0) / Math.max(1, samples.length);
        return {
            pictures: samples.length,
            fps: round(samples.length / seconds, 1),
            avgMs: round(avg * 1000, 1),
            worstMs: round(Math.max(...samples.map(Math.abs), 0) * 1000, 1),
            dropped: state.stats.dropped - dropped,
            clockRate: round((k.clockNow() - clock0) / seconds, 3),
        };
    }

    // --- The steps ---

    await step('start', async () => {
        check(state.config.mute, 'the self-test must be silent');
        check(k.host.kind === 'webgl', 'drawing on the CPU from the start: no WebGL2', { kind: k.host.kind });
        return { renderer: k.host.kind, native: state.config.native || false,
                 sharedMemory: !!(app.capabilities && app.capabilities.sharedMemory), sampleRate: k.audio.sampleRate };
    });

    await step('open main.mkv', async () => {
        const info = await open('main');
        check(info.video && info.video.codec === 'mpeg2video' && info.video.width === 1280, 'video', info.video);
        check(info.audio && info.audio.codec === 'aac', 'audio', info.audio);
        check(info.tracks.subtitles.length === 2, 'two subtitle tracks', info.tracks.subtitles);
        check(info.subtitle && info.subtitle.bitmap, 'the default (DVD, bitmap) track chosen', info.subtitle);
        check(Math.abs(info.duration - 8) < 0.2, 'duration', info.duration);
        return { video: info.video, audio: info.audio, subtitle: info.subtitle };
    });

    await step('playback in sync', async () => {
        await sleep(1200);
        const sync = await measureSync(2000);
        check(sync.fps > 22 && sync.fps < 28, '25 pictures a second', sync);
        check(Math.abs(sync.avgMs) < 6 && sync.worstMs < 25, 'pictures within a few ms of the sound', sync);
        check(Math.abs(sync.clockRate - 1) < 0.05, 'the clock runs at 1×', sync);
        return { ...sync, hardware: state.stats.hw };
    });

    await step('pixels match FFmpeg (GPU)', async () => {
        await pause();
        await seekExact(5);
        const result = await compareWithFFmpeg(clips.main, 5, 'main @5s');
        check(result.frame === 125, 'the frame shown is number 125', result);
        return result;
    });

    await step('native video: drawn under the page, straight from the GPU decoder', async () => {
        if (!state.config.native) return { native: false };  // (this platform, or --video=web)
        check(state.lastMeta.native, 'the GPU-decoded picture is not drawn natively', state.lastMeta);
        const stats = (await app.native.stats()).native;
        check(stats && stats.presented > 0 && stats.errors === 0, 'pictures drawn, no errors', stats);
        check(stats.held <= 10, 'only a few pictures held on the GPU', stats);
        check(getComputedStyle(document.body).backgroundColor === 'rgba(0, 0, 0, 0)', 'the page is see-through');
        return { output: state.config.native, ...stats };
    });

    await step('exact seeks', async () => {
        const out = [];
        for (const t of [2, 6.48, 0.2, 7, 3.333]) {
            const start = performance.now();
            await seekExact(t);
            const ms = Math.round(performance.now() - start);
            const expected = Math.floor(t * 25 + 1e-6);
            const frame = frameNumber(await readback());
            out.push({ t, frame, expected, ms });
            check(frame === expected, `seek to ${t}: frame ${frame}, not ${expected}`, out);
        }
        return out;
    });

    await step('pause holds', async () => {
        const before = k.currentTime();
        await sleep(500);
        const after = k.currentTime();
        check(Math.abs(after - before) < 0.001, 'the clock moved while paused', { before, after });
        return { before: round(before, 3), after: round(after, 3) };
    });

    await step('frame stepping', async () => {
        await seekExact(3);
        const seen = [];
        const stepOnce = async (direction) => {
            const start = performance.now();
            const serial = state.serial;
            const drawn = state.stats.drawn;
            await k.step(direction);
            await waitFor(() => state.stats.drawn !== drawn && state.drawnSerial === state.serial, 4000, 'the stepped picture');
            await sleep(20);
            const frame = frameNumber(await readback());
            seen.push({ direction, frame, ms: Math.round(performance.now() - start), newSerial: state.serial !== serial });
            return frame;
        };
        const expect = [[-1, 74], [-1, 73], [-1, 72], [1, 73], [1, 74], [1, 75], [1, 76]];
        for (const [direction, frame] of expect) {
            const got = await stepOnce(direction);
            check(got === frame, `step ${direction > 0 ? 'on' : 'back'}: frame ${got}, not ${frame}`, seen);
        }
        check(Math.abs(k.currentTime() - 76 / 25) < 0.002, 'the time shown is the picture\'s', { t: k.currentTime() });
        // The first step back decodes from the keyframe; the next ones come from the cache.
        const cachedBack = seen.slice(1, 3).every((s) => s.ms < 80);
        check(cachedBack, 'stepping back again should be instant (the step cache)', seen);
        return seen;
    });

    await step('frame buttons |< < > >|', async () => {
        await seekExact(4);
        const click = async (id) => {
            const drawn = state.stats.drawn;
            document.getElementById(id).click();
            await waitFor(() => state.stats.drawn !== drawn && state.drawnSerial === state.serial, 4000, `${id} to show a picture`);
            await sleep(20);
            return frameNumber(await readback());
        };
        const back = await click('frame-back');
        const on = await click('frame-forward');
        const onAgain = await click('frame-forward');
        check(back === 99 && on === 100 && onAgain === 101, 'the buttons step one picture', { back, on, onAgain });
        check(state.paused, 'stepping pauses');
        return { back, on, onAgain };
    });

    await step('play on after stepping', async () => {
        k.setPaused(false);
        await sleep(800);
        const sync = await measureSync(1000);
        check(Math.abs(sync.avgMs) < 6 && sync.fps > 22, 'in sync again', sync);
        return sync;
    });

    await step('speed wheel (as MLVRaw Lab\'s): scroll, drag, click, ¼× to 4×', async () => {
        const wheel = document.getElementById('speed-wheel');
        const value = document.getElementById('speed-value');
        const read = () => value.textContent;
        const scroll = (notches, ctrlKey = false) => wheel.dispatchEvent(
            new WheelEvent('wheel', { deltaY: notches > 0 ? -100 : 100, ctrlKey, cancelable: true, bubbles: true }));
        await pause();
        const seen = [read()];
        for (let i = 0; i < 4; i++) { scroll(1); seen.push(read()); }            // 2×, 3×, 4×, 4× (the most)
        for (let i = 0; i < 6; i++) { scroll(-1); seen.push(read()); }           // 3×, 2×, 1×, 0.75×, 0.5×, 0.25×
        scroll(-1); seen.push(read());                                         // 0.25× (the least)
        scroll(1, true); seen.push(read());                                    // Ctrl: tenths, 0.3×
        value.click(); seen.push(read());                                      // 1×
        const rect = wheel.getBoundingClientRect();
        const drag = (dx) => {
            const x = rect.left + rect.width / 2;
            const y = rect.top + rect.height / 2;
            wheel.dispatchEvent(new PointerEvent('pointerdown', { clientX: x, clientY: y, button: 0, pointerId: 1, bubbles: true }));
            wheel.dispatchEvent(new PointerEvent('pointermove', { clientX: x + dx, clientY: y, pointerId: 1, bubbles: true }));
            wheel.dispatchEvent(new PointerEvent('pointerup', { clientX: x + dx, clientY: y, pointerId: 1, bubbles: true }));
        };
        drag(160); seen.push(read());                                          // one octave: 2×
        drag(-320); seen.push(read());                                         // two back: 0.5×
        wheel.dispatchEvent(new MouseEvent('dblclick', { bubbles: true })); seen.push(read());  // 1×
        const expected = ['1×', '2×', '3×', '4×', '4×', '3×', '2×', '1×', '0.75×', '0.5×', '0.25×', '0.25×', '0.3×', '1×', '2×', '0.5×', '1×'];
        check(seen.join() === expected.join(), 'the wheel\'s speeds', { seen, expected });
        await sleep(300);
        const menu = document.getElementById('menu-button');
        menu.click();
        await sleep(50);
        const menuText = document.getElementById('menu').textContent;
        check(!/Speed|0\.25×|Keys|In and out|Repeat|Set in|Set out/.test(menuText),
              'the menu has no speed, in and out, repeat or "Keys" item', { menuText });
        document.getElementById('menu-help').click();
        await sleep(50);
        const keys = document.getElementById('keys');
        const keysShown = !keys.hidden;
        check(keysShown && document.getElementById('menu').hidden, 'clicking HELP opens the keys', { keysShown });
        // As About: a click inside keeps it, one outside closes it, and so does Esc.
        const press = (target) => target.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true }));
        press(keys.querySelector('dl'));
        keys.querySelector('dl').click();
        const keptInside = !keys.hidden;
        press(document.getElementById('stage'));
        const closedOutside = keys.hidden;
        menu.click();
        await sleep(50);
        document.getElementById('menu-help').click();
        await sleep(50);
        document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }));
        await sleep(30);
        const closedByEsc = keys.hidden;
        check(keptInside && closedOutside && closedByEsc, 'the keys close on a click outside or Esc, not inside',
              { keptInside, closedOutside, closedByEsc });
        // About, below Help: the about box, over the player with nothing dimmed; Esc closes it.
        menu.click();
        await sleep(50);
        const headings = [...document.querySelectorAll('#menu h3')].map((h) => h.textContent.trim().toUpperCase());
        check(headings.indexOf('ABOUT') === headings.indexOf('HELP') + 1, 'About right below Help', { headings });
        document.getElementById('menu-about').click();
        await sleep(50);
        const about = document.getElementById('about');
        const aboutText = about.textContent;
        const shown = !about.hidden && document.getElementById('menu').hidden;
        const box = about.getBoundingClientRect();
        // Nothing over the page but the box: the point beside it is the page's own.
        const beside = document.elementFromPoint(Math.max(2, box.left - 40), box.top + box.height / 2);
        check(shown && /Version \d/.test(aboutText) && /FFmpeg \S+/.test(aboutText) && aboutText.includes('© 2026 Bouncyball') && aboutText.includes('Dedicato al mio caro amico KAA') && aboutText.includes('WebGL2'),
              'About shows the version, FFmpeg\'s, the copyright', { shown, aboutText });
        // WebKitGTK: which of its builds, API 6.0 (GTK 4) or API 4.1 (GTK 3).
        check(!aboutText.includes('WebKitGTK') || /WebKitGTK \S+ \(API \d+\.\d+, GTK \d\)/.test(aboutText),
              'About names WebKitGTK\'s API and GTK', { aboutText });
        check(!about.contains(beside) && getComputedStyle(document.body).filter === 'none' && !document.querySelector('.backdrop'),
              'nothing dimmed around it', { beside: beside && (beside.id || beside.tagName) });
        document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }));
        await sleep(30);
        check(about.hidden, 'Esc closes About');
        return { seen };
    });

    await step('speed 2×, 4× and 0.5× (sound keeps time)', async () => {
        // The clip is 8 s: each speed is measured from 0.5 s for 1 s (4× ends at about 6 s).
        const result = {};
        k.setPaused(false);
        try {
            for (const rate of [2, 4, 0.5]) {
                await k.seek(0.5, true);
                await k.setSpeed(rate);
                await sleep(300);
                const sync = await measureSync(1000);
                result[rate] = sync;
                check(Math.abs(sync.clockRate - rate) < 0.08 * rate, `the clock at ${rate}×`, sync);
                check(Math.abs(sync.avgMs) < 25 * Math.max(1, rate), `pictures with the sound at ${rate}×`, sync);
            }
        } finally {
            await k.setSpeed(1);  // (whatever happened: the next steps play at 1×)
        }
        // Back at 1×: every picture again at once (being behind at 4× mustn't carry over).
        await sleep(400);
        const back = await measureSync(1000);
        result.backTo1 = back;
        check(back.fps > 22 && Math.abs(back.clockRate - 1) < 0.05 && Math.abs(back.avgMs) < 10, 'back at 1×, full rate', back);
        return result;
    });

    await step('bitmap subtitles (DVD)', async () => {
        await pause();
        const at = async (t) => {
            await seekExact(t);
            await sleep(50);
            const { w, h, pixels } = await readback();
            const x = 300;
            const y = h - 1 - 600;  // the box's middle on the 1280×720 canvas
            const o = (y * w + x) * 4;
            return [pixels[o], pixels[o + 1], pixels[o + 2]];
        };
        const during = await at(1.5);
        const after = await at(2.5);
        // The box's colour, as the DVD encoder's palette has it: a strong yellow. The picture
        // there is a dark grey (the moving bar's background).
        const isBox = (c) => c[0] > 200 && c[1] > 170 && c[2] < 90;
        check(isBox(during), 'the subtitle box shows at 1.5 s', { during });
        check(!isBox(after) && after[0] < 100, 'and is gone at 2.5 s', { after });
        return { during, after };
    });

    await step('text subtitles (SubRip), switching tracks', async () => {
        const text = state.info.tracks.subtitles.find((t) => !t.bitmap);
        const token = state.info.token;
        await k.selectTracks(state.info.audioTrack, text.index);
        await waitFor(() => state.info.token !== token && state.drawnSerial === state.serial, 6000, 'the file to open again');
        check(state.info.subtitleTrack === text.index, 'the text track chosen', state.info);
        check(state.paused, 'still paused after choosing a track');
        const shown = {};
        for (const t of [1.5, 2.5, 3.5]) {
            await seekExact(t);
            await sleep(80);
            shown[t] = document.getElementById('subtitle').textContent;
        }
        check(shown[1.5] === 'First line' && shown[2.5] === '' && shown[3.5] === 'Second\nline', 'the right text at each time', shown);
        return shown;
    });

    await step('[ ] buttons, clear, repeat (as MLVRaw Lab\'s)', async () => {
        const $ = (id) => document.getElementById(id);
        const seekBar = $('seek');
        const end = state.info.duration;
        // The painted range, in seconds of the file, from the box's two ends on the bar.
        const marks = () => {
            const box = seekBar.querySelector('.loop');
            return { in: state.loop.in, out: state.loop.out, inLit: $('mark-in').classList.contains('set'),
                     outLit: $('mark-out').classList.contains('set'), knob: seekBar.classList.contains('ranged'), box: !box.hidden,
                     from: round(Number(seekBar.style.getPropertyValue('--from')) * end, 2),
                     to: round(Number(seekBar.style.getPropertyValue('--to')) * end, 2) };
        };
        await pause();
        await seekExact(1);
        $('mark-in').click();
        const inOnly = marks();
        check(Math.abs(inOnly.in - 1) < 0.001 && inOnly.inLit && !inOnly.outLit && inOnly.box && inOnly.from === 1 &&
              inOnly.to === round(end, 2), 'in alone: painted from it to the end', inOnly);
        await seekExact(2);
        $('mark-out').click();
        const set = marks();
        check(Math.abs(set.out - 2) < 0.001 && set.inLit && set.outLit && set.knob && set.box && set.from === 1 && set.to === 2,
              'out too: painted from in to out', set);
        const colour = getComputedStyle(seekBar.querySelector('.loop')).backgroundColor;
        const progress = getComputedStyle(seekBar.querySelector('.fill')).backgroundColor;
        check(colour === progress && colour === 'rgb(76, 141, 255)', 'the range is solid, the progress bar\'s own blue', { colour, progress });
        // The solid progress only inside the range: from the in point to the playhead (here at 2,
        // the out point: the whole range), and nothing of it before the in point.
        const bar = seekBar.querySelector('.track').getBoundingClientRect();
        const fill = seekBar.querySelector('.fill').getBoundingClientRect();
        const fillFrom = round(((fill.left - bar.left) / bar.width) * end, 1);
        const fillTo = round(((fill.right - bar.left) / bar.width) * end, 1);
        check(fillFrom === 1 && fillTo === 2, 'the progress is drawn from the in point to the playhead only', { fillFrom, fillTo });
        await seekExact(0.5);
        $('mark-out').click();
        const clamped = marks();
        check(Math.abs(clamped.out - 1) < 0.001 && clamped.from === 1 && clamped.to === 1, 'an out point before the in point stops at it', clamped);
        await seekExact(2);
        $('mark-out').click();
        $('mark-in').dispatchEvent(new MouseEvent('click', { altKey: true, bubbles: true }));
        const altCleared = marks();
        check(altCleared.in === null && !altCleared.inLit && Math.abs(altCleared.out - 2) < 0.001 && altCleared.knob &&
              altCleared.box && altCleared.from === 0 && altCleared.to === 2, 'Alt+click puts the in point back to the start', altCleared);
        // A double-click on [ (its two clicks set the in point first) clears the range.
        $('mark-in').click();
        $('mark-in').click();
        $('mark-in').dispatchEvent(new MouseEvent('dblclick', { bubbles: true }));
        const cleared = marks();
        check(cleared.in === null && cleared.out === null && !cleared.knob && !cleared.box, 'a double-click on [ clears the range: the whole file again', cleared);
        await seekExact(2);
        $('mark-out').click();
        $('mark-out').dispatchEvent(new MouseEvent('dblclick', { bubbles: true }));
        const clearedByOut = marks();
        check(clearedByOut.in === null && clearedByOut.out === null && !clearedByOut.box, 'and one on ] too', clearedByOut);
        check(!document.getElementById('clear-range'), 'no clear button');
        $('repeat').click();
        const on = { repeat: state.repeat, pressed: $('repeat').getAttribute('aria-pressed') };
        $('repeat').click();
        const off = { repeat: state.repeat, pressed: $('repeat').getAttribute('aria-pressed') };
        check(on.repeat && on.pressed === 'true' && !off.repeat && off.pressed === 'false', 'repeat toggles', { on, off });
        return { inOnly, set, clamped, altCleared, cleared, on, off };
    });

    await step('in and out points loop', async () => {
        await seekExact(0.5);
        k.setLoopPoint('in', 1);
        k.setLoopPoint('out', 2);
        await k.seek(1, true);
        k.setPaused(false);
        const times = [];
        const start = performance.now();
        while (performance.now() - start < 2600) {
            await sleep(100);
            times.push(round(k.currentTime(), 2));
        }
        const wrapped = times.some((t, i) => i > 0 && t < times[i - 1] - 0.5);
        check(wrapped, 'played round from the out point to the in point', times);
        check(times.every((t) => t > 0.9 && t < 2.15), 'stayed between in and out', times);
        await pause();
        return { times };
    });

    await step('export the in–out range (stream copy)', async () => {
        const path = `${config.folder}/range.mkv`;
        const result = await k.exportRange(path);
        check(result && result.path === path, 'exported', result);
        const probe = await app.native.testProbe(path);
        check(!probe.error, 'the export opens', probe);
        // From the keyframe at or before 1 s (every 12 pictures: 0.96 s) to 2 s.
        check(probe.duration > 0.95 && probe.duration < 1.3, 'about a second long', probe);
        const types = probe.streams.map((s) => s.type).sort();
        check(types.includes('video') && types.includes('audio') && types.includes('subtitle'), 'every stream copied', probe);
        k.clearLoop();
        return probe;
    });

    await step('save the frame as PNG', async () => {
        await seekExact(4);
        const path = `${config.folder}/frame.png`;
        const saved = await k.saveFrame(path);
        check(saved && saved.path === path, 'saved', saved);
        // Read back by FFmpeg: the same picture (the right way up), frame 100.
        const png = await app.native.testReference(path, 0);
        check(!png.error, 'the PNG opens', png);
        const { w, h, pixels } = await readback();
        let diff = 0;
        for (let y = 0; y < h; y++) {
            for (let x = 0; x < w; x++) {
                const o = ((h - 1 - y) * w + x) * 4;
                const r = (y * w + x) * 3;
                diff = Math.max(diff, Math.abs(pixels[o] - png.rgb[r]), Math.abs(pixels[o + 1] - png.rgb[r + 1]),
                                Math.abs(pixels[o + 2] - png.rgb[r + 2]));
            }
        }
        check(diff <= 1, 'the PNG holds the picture shown', { diff });
        return { w: png.w, h: png.h, diff };
    });

    await step('repeat', async () => {
        k.toggleRepeat();
        await seekExact(7.4);
        k.setPaused(false);
        await waitFor(() => k.currentTime() < 1, 3000, 'playback to start again');
        k.toggleRepeat();
        await pause();
        return { repeat: true };
    });

    await step('the sound ends before the picture: the end comes, repeat goes round', async () => {
        await open('shortsound');
        check(state.info.audio && state.info.duration > 1.9, 'a 2 s picture with 1.5 s of sound', { duration: state.info.duration });
        k.toggleRepeat();
        k.setPaused(false);
        await waitFor(() => k.currentTime() > 1.9, 4000, 'the pictures after the sound');
        await waitFor(() => k.currentTime() < 1, 3000, 'repeat to go round');
        k.toggleRepeat();
        await waitFor(() => state.ended, 5000, 'the end, without repeat');
        return { lastPts: state.lastPts };
    });

    await step('end of file', async () => {
        await open('main');
        await seekExact(7.5);
        k.setPaused(false);
        await waitFor(() => state.ended, 3000, 'the end');
        check(document.body.classList.contains('ended'), 'the replay button shows');
        return { lastPts: state.lastPts };
    });

    await step('hidden: no pictures, time goes on', async () => {
        await seekExact(1);
        k.setPaused(false);
        await sleep(500);
        await app.native.hidden(true);
        await sleep(400);  // (what was already sent is drawn)
        const drawn = state.stats.drawn;
        const t0 = k.currentTime();
        await sleep(1500);
        const whileHidden = { pictures: state.stats.drawn - drawn, clock: round(k.currentTime() - t0, 2) };
        await app.native.hidden(false);
        await sleep(600);
        const sync = await measureSync(1000);
        await pause();
        check(whileHidden.pictures <= 8, 'pictures stop coming while hidden', whileHidden);
        check(Math.abs(whileHidden.clock - 1.5) < 0.2, 'the sound and its clock go on', whileHidden);
        check(sync.fps > 22 && Math.abs(sync.avgMs) < 6, 'pictures again, in sync, once shown', sync);
        return { whileHidden, after: sync };
    });

    // macOS freezes the page while the window goes into or out of full screen (~0.6 s; frozen
    // here as it does, the same everywhere): it holds every video slot meanwhile, so decoding
    // waits and comes back late. That must not start decoding only reference pictures (a third of
    // them in this clip, for a second and more): the frame rate is back at once.
    await step('the page frozen for 0.6 s (macOS full screen): the frame rate is back at once', async () => {
        await open('main');
        await seekExact(1);
        k.setPaused(false);
        await sleep(500);
        const late = (await app.native.stats()).late;
        const end = performance.now() + 600;
        while (performance.now() < end) { /* frozen: no ticks, timers or slots handed back */ }
        await sleep(400);  // (what came late is passed over)
        const sync = await measureSync(1000);
        sync.late = (await app.native.stats()).late - late;
        await pause();
        check(sync.late > 0, 'pictures came late after the freeze (else this step tests nothing)', sync);
        check(sync.fps > 22 && Math.abs(sync.avgMs) < 6, 'every picture again soon after it', sync);
        return sync;
    });

    await step('GPU lost and restored', () => withWebOutput(async () => {
        await open('main');
        await pause();
        await seekExact(5);
        check(!state.lastMeta.native, 'drawn by the page (WebGL)');
        const ext = k.host.renderer.lose();
        check(ext, 'WEBGL_lose_context is there');
        await waitFor(() => k.host.renderer.lost, 2000, 'the context to be lost');
        ext.restoreContext();
        await waitFor(() => !k.host.renderer.lost, 3000, 'the context to come back');
        await waitFor(() => state.drawnSerial === state.serial && k.host.renderer.hasPicture, 3000, 'the picture again');
        await sleep(50);
        return compareWithFFmpeg(clips.main, 5, 'after restore');
    }));

    await step('CPU renderer (no GPU)', () => withWebOutput(async () => {
        if (state.lastMeta.native) {
            await open('main');
            await pause();
            await seekExact(5);
        }
        k.host.use('cpu');
        try {
            await waitFor(() => k.host.kind === 'cpu' && state.drawnSerial === state.serial && k.host.renderer.hasPicture, 4000, 'a picture on the CPU');
            await sleep(50);
            return await compareWithFFmpeg(clips.main, 5, 'CPU renderer');
        } finally {
            if (k.host.kind !== 'webgl') k.host.use('webgl');
            await waitFor(() => k.host.kind === 'webgl' && state.drawnSerial === state.serial && k.host.renderer.hasPicture, 4000, 'back on the GPU');
        }
    }));

    const formats = [['ten', '10-bit 4:2:0 FFV1 (16-bit textures)'], ['prores', 'ProRes 4:2:2 10-bit'], ['odd', '641×361 4:4:4']];
    if (clips.av1) formats.push(['av1', 'AV1 (on the GPU\'s decoder where there is one, else dav1d)']);
    for (const [name, label] of formats) {
        await step(label, async () => {
            const info = await open(name);
            await pause();
            await seekExact(1);
            const result = await compareWithFFmpeg(clips[name], 1, name);
            check(result.frame === 25, 'frame 25 at 1 s', result);
            return { decoder: `${info.video.codec}${info.video.hardware ? ` on ${info.video.hardware}` : ' (software)'}`,
                     output: info.video.outputFormat, audio: info.audio && info.audio.codec, ...result };
        });
    }

    // A grey PQ signal (0..1) as SDR, the way both renderers tone map (BT.2390 to 203 nits from a
    // 1000-nit peak, BT.1886), 0..255.
    function sdrGrey(e, peak = 1000) {
        const M1 = 2610 / 16384, M2 = (2523 / 4096) * 128, C1 = 3424 / 4096, C2 = (2413 / 4096) * 32, C3 = (2392 / 4096) * 32;
        const clamp = (v) => Math.min(Math.max(v, 0), 1);
        const toLinear = (v) => { const p = clamp(v) ** (1 / M2); return (Math.max(p - C1, 0) / (C2 - C3 * p)) ** (1 / M1); };
        const toPq = (y) => { const p = clamp(y) ** M1; return ((C1 + C2 * p) / (1 + C3 * p)) ** M2; };
        let nits = toLinear(e) * 10000;
        const srcPq = toPq(peak / 10000);
        const maxLum = toPq(203 / 10000) / srcPq;
        if (nits > 1e-4 && maxLum < 1) {
            const e1 = Math.min(toPq(nits / 10000) / srcPq, 1);
            const ks = 1.5 * maxLum - 0.5;
            let e2 = e1;
            if (e1 > ks) {
                const t = (e1 - ks) / (1 - ks);
                e2 = (2 * t ** 3 - 3 * t ** 2 + 1) * ks + (t ** 3 - 2 * t ** 2 + t) * (1 - ks) + (-2 * t ** 3 + 3 * t ** 2) * maxLum;
            }
            nits = toLinear(e2 * srcPq) * 10000;
        }
        return 255 * clamp(nits / 203) ** (1 / 2.4);
    }

    await step('HDR (PQ): tone mapped to SDR, natively and in the page alike', async () => {
        const grab = async () => {
            await open('pq');
            await pause();
            await seekExact(1);
            check(state.lastMeta.trc === 'pq', 'the picture is PQ', state.lastMeta);
            return { native: !!state.lastMeta.native, ...(await readback()) };
        };
        // The grey ramp (the picture's top quarter): its code values read as PQ.
        const ramp = ({ w, h, pixels }) => [0.25, 0.4, 0.5, 0.6, 0.75].map((f) => {
            const x = Math.round(f * (w - 1));
            const o = ((h - 1 - Math.round(h * 0.14)) * w + x) * 4;
            const code = Math.round(16 + (219 * x) / (w - 1));
            return { code, got: pixels[o], expected: Math.round(sdrGrey((code - 16) / 219)) };
        });
        const first = await grab();
        check(frameNumber(first) === 25, 'frame 25 at 1 s', { frame: frameNumber(first) });
        const output = first.native ? (await app.native.stats()).native.output : 'web';
        const firstRamp = ramp(first);
        check(firstRamp.every((r) => Math.abs(r.got - r.expected) <= 4), 'the grey ramp tone mapped (not washed out)', firstRamp);
        if (!first.native) return { output, ramp: firstRamp };
        // The page's way: the same SDR picture.
        const web = await withWebOutput(grab);
        check(!web.native, 'drawn by the page');
        let sum = 0;
        for (let i = 0; i < first.pixels.length; i += 4) {
            sum += Math.max(Math.abs(first.pixels[i] - web.pixels[i]), Math.abs(first.pixels[i + 1] - web.pixels[i + 1]),
                            Math.abs(first.pixels[i + 2] - web.pixels[i + 2]));
        }
        const mean = round(sum / (first.pixels.length / 4), 2);
        check(mean < 1.5, 'native and page tone mapping agree', { mean });
        check(['tonemapped', 'hdr10'].includes(output), 'the native output took the HDR way', { output });
        return { output, ramp: firstRamp, nativeVsPage: mean };
    });

    await step('sound only (FLAC 44.1 kHz, resampled)', async () => {
        const info = await open('tone');
        check(!info.video && info.audio.sampleRate === 44100, 'sound only', info);
        await sleep(500);
        const t0 = k.currentTime();
        await sleep(1000);
        const rate = k.currentTime() - t0;
        check(Math.abs(rate - 1) < 0.08, 'the clock runs', { rate });
        await waitFor(() => state.ended, 3500, 'the end');
        return { rate: round(rate, 3), levels: k.audio.levels().map((l) => round(l, 2)) };
    });

    await step('previous and next clip in the folder', async () => {
        // The clips folder in natural order: av1.mkv (when made), broken.mkv, four3.mkv, main.mkv, odd.mkv, pq.mkv, prores.mov, ten.mkv, tone.flac
        await open('main');
        await waitFor(() => k.neighbours.next !== null, 2000, 'the neighbours');
        const atMain = { ...k.neighbours };
        check(atMain.previous === 'four3.mkv' && atMain.next === 'odd.mkv', 'main.mkv\'s neighbours', atMain);
        const token = state.info.token;
        document.getElementById('next-clip').click();
        await waitFor(() => state.info && state.info.token !== token && state.info.name === 'odd.mkv', 6000, 'odd.mkv');
        const back = state.info.token;
        document.getElementById('previous-clip').click();
        await waitFor(() => state.info && state.info.token !== back && state.info.name === 'main.mkv', 6000, 'main.mkv again');
        await open('tone');
        await waitFor(() => k.neighbours.previous === 'ten.mkv', 2000, 'tone.flac\'s neighbours');
        const last = { ...k.neighbours, nextDisabled: document.getElementById('next-clip').disabled,
                       framesDisabled: document.getElementById('frame-back').disabled };
        check(last.next === null && last.nextDisabled, 'the last clip has no next', last);
        check(last.framesDisabled, 'no frame stepping without video', last);
        return { atMain, last };
    });

    await step('switching clips of other sizes keeps the draw loop going', async () => {
        // main 1280×720, odd 641×361, prores and ten 640×360: each switch replaces the video
        // stream (and frees its memory) while the last file's pictures may still be queued.
        let errors = 0;
        const onError = () => { errors++; };
        window.addEventListener('error', onError);
        // As a person does: each clip plays a moment (its pictures queued ahead), then >| or |<.
        // The folder: broken.mkv, main.mkv, odd.mkv, prores.mov, ten.mkv, tone.flac.
        await open('main');
        k.setPaused(false);
        for (const id of ['next-clip', 'next-clip', 'next-clip', 'previous-clip', 'previous-clip', 'previous-clip', 'next-clip', 'previous-clip']) {
            await sleep(900);
            const token = state.info.token;
            document.getElementById(id).click();
            await waitFor(() => state.info && state.info.token !== token, 6000, id);
        }
        await waitFor(() => state.info.name === 'main.mkv' && state.drawnSerial === state.serial, 4000, 'main.mkv playing');
        await sleep(600);
        const sync = await measureSync(1200);
        window.removeEventListener('error', onError);
        const refresh = round(1000 / state.stats.frameMs, 0);
        check(sync.fps > 22 && sync.dropped < 3 && refresh > 40, 'every picture drawn, the loop at the screen\'s refresh', { sync, refresh, errors });
        await pause();
        return { sync, refresh };
    });

    await step('controls: |< [ < play > ] >| repeat, the timecode, the speed centred; the fader between its meters, 0 dB under theirs', async () => {
        await open('main');
        await pause();
        await seekExact(5.2);  // frame 130 at 25 fps
        await sleep(50);
        const shown = { current: document.getElementById('current').textContent, duration: document.getElementById('duration').textContent };
        check(shown.current === '00:00:05:05' && /^00:00:0[78]:\d\d$/.test(shown.duration), 'the timecode HH:MM:SS:FF', shown);
        // No control keeps the focus (the keys stay the player's), and Tab selects none.
        const focused = [];
        for (const control of document.querySelectorAll('#controls button, #controls input, #seek')) {
            control.focus();
            if (document.activeElement === control) focused.push(control.id);
        }
        check(focused.length === 0, 'no control takes the focus', focused);
        const tab = new KeyboardEvent('keydown', { key: 'Tab', bubbles: true, cancelable: true });
        document.dispatchEvent(tab);
        check(tab.defaultPrevented, 'Tab selects nothing');
        const box = (id) => document.getElementById(id).getBoundingClientRect();
        const left = box('meter-left');
        const right = box('meter-right');
        const slider = box('volume');
        const menu = box('menu-button');
        const time = box('time');
        const wheel = box('speed-wheel');
        const speed = document.querySelector('#controls .speed').getBoundingClientRect();
        const mute = box('mute');
        const repeat = box('repeat');
        const next = box('next-clip');
        const layout = { left: [left.x, left.y, left.width, left.height], right: [right.x, right.y, right.width, right.height],
                         slider: [slider.x, slider.y, slider.width], menu: menu.x, time: [time.left, time.right],
                         wheel: [wheel.left, wheel.right, wheel.height], repeat: repeat.left, next: next.right,
                         speed: [speed.left, speed.right], mute: mute.left };
        check(left.width > left.height * 10 && right.width > right.height * 10, 'the meters are rows of dots', layout);
        check(left.bottom <= slider.top + 1 && Math.abs(left.left - slider.left) < 2, 'the left meter sits above the slider', layout);
        check(right.top >= slider.bottom - 1 && Math.abs(right.left - slider.left) < 2, 'the right meter sits below it', layout);
        check(slider.right < menu.left && slider.left > time.right, 'between the time and the settings button', layout);
        check(repeat.left >= next.right && time.left > repeat.right && speed.left > time.right, 'after >|: repeat, then the time, then the speed', layout);
        const gapCentre = (time.right + mute.left) / 2;
        check(Math.abs((speed.left + speed.right) / 2 - gapCentre) < 2, 'the speed centred between the time and the mute button', { ...layout, gapCentre });
        check(wheel.height <= 9.5, 'the speed wheel is slim', layout);
        // The window's narrowest (C++'s minWidth) still holds the whole row, drawn closer as it is
        // in a window narrower than 1100 px (body.compact).
        k.setLoopPoint('in', 1);
        const compact = document.body.classList.contains('compact');
        document.body.classList.add('compact');
        await sleep(30);
        const row = document.querySelector('#controls .row');
        const rowStyle = getComputedStyle(row);
        const bar = getComputedStyle(document.getElementById('controls'));
        let needed = parseFloat(rowStyle.paddingLeft) + parseFloat(rowStyle.paddingRight) +
                     parseFloat(bar.paddingLeft) + parseFloat(bar.paddingRight);
        let parts = 0;
        for (const c of row.children) {
            if (c.classList.contains('spacer') || c.hidden) continue;
            const s = getComputedStyle(c);
            needed += c.getBoundingClientRect().width + parseFloat(s.marginLeft) + parseFloat(s.marginRight);
            parts++;
        }
        needed += (parseFloat(rowStyle.columnGap) || 0) * (parts - 1);
        document.body.classList.toggle('compact', compact);
        k.clearLoop();
        check(needed <= state.config.minWidth, 'the narrowest window holds the controls', { needed: Math.ceil(needed), minWidth: state.config.minWidth });
        const order = [...document.querySelectorAll('#controls .row > button, #controls .row > .volume')].map((e) => e.id || e.className);
        check(order.slice(0, 8).join() === 'previous-clip,mark-in,frame-back,play,frame-forward,mark-out,next-clip,repeat',
              'the transport |< [ < play > ] >| and repeat', order);
        // The knob at 0 dB: its centre right under the meters' 0 dB (after 24 of their 30 dots: under
        // the last six).
        const input = document.getElementById('volume');
        const saved = { volume: state.volume, muted: state.muted };
        input.value = '0';
        input.dispatchEvent(new Event('input', { bubbles: true }));
        const fraction = (0 - Number(input.min)) / (Number(input.max) - Number(input.min));
        const knob = slider.left + 4.5 + fraction * (slider.width - 9);
        const zeroDb = left.left + (left.width * 24) / 30;
        const mark = document.querySelector('.fader .zero').getBoundingClientRect();
        check(Math.abs(knob - zeroDb) < 1 && Math.abs(mark.left + mark.width / 2 - zeroDb) < 1,
              'the knob at 0 dB and the 0 dB mark sit under the 0 dB of the meters', { knob, zeroDb, mark: mark.left });
        // A double-click on the knob puts it back to 0 dB; one on the track elsewhere doesn't.
        input.value = '-12';
        input.dispatchEvent(new Event('input', { bubbles: true }));
        const at = (db) => 4.5 + ((db - Number(input.min)) / (Number(input.max) - Number(input.min))) * (input.clientWidth - 9);
        input.dispatchEvent(new MouseEvent('dblclick', { bubbles: true, clientX: slider.left + at(-12), clientY: slider.top + 2 }));
        const reset = state.volume;
        input.value = '-12';
        input.dispatchEvent(new Event('input', { bubbles: true }));
        input.dispatchEvent(new MouseEvent('dblclick', { bubbles: true, clientX: slider.left + at(-30), clientY: slider.top + 2 }));
        const notReset = state.volume;
        check(reset === 0 && notReset === -12, 'a double-click on the knob resets the volume to 0 dB', { reset, notReset });
        k.setVolume(saved.volume, saved.muted);
        return { shown, layout, order, knob: round(knob, 1), zeroDb: round(zeroDb, 1), max: round(Number(input.max), 2) };
    });

    await step('the meters follow the volume (after it, before the mute)', async () => {
        const input = document.getElementById('volume');
        const setDb = (db) => { input.value = String(db); input.dispatchEvent(new Event('input', { bubbles: true })); };
        await open('main');
        const loudest = async (db) => {
            setDb(db);
            await seekExact(2);
            k.setPaused(false);
            let peak = 0;
            const start = performance.now();
            while (performance.now() - start < 700) {
                await sleep(16);
                peak = Math.max(peak, ...k.audio.levels());
            }
            await pause();
            return peak;
        };
        const at0 = await loudest(0);
        const atMinus12 = await loudest(-12);
        setDb(0);
        const ratio = round(atMinus12 / at0, 3);
        check(at0 > 0.01, 'the meters see the sound (the self-test is muted after them)', { at0 });
        check(Math.abs(ratio - 0.251) < 0.08, '-12 dB on the fader: a quarter of the level on the meters', { at0, atMinus12, ratio });
        return { at0: round(at0, 3), atMinus12: round(atMinus12, 3), ratio };
    });

    await step('the window fits the shape of the video', async () => {
        const shape = () => round(window.innerWidth / window.innerHeight, 3);
        const settle = () => sleep(400);
        await open('four3');
        await settle();
        const four3 = shape();
        await open('main');
        await settle();
        const wide = shape();
        check(Math.abs(four3 - 4 / 3) < 0.02, 'a 4:3 video: the page area 4:3', { four3 });
        check(Math.abs(wide - 16 / 9) < 0.02, 'then a 16:9 one: 16:9', { wide });
        return { four3, wide, size: [window.innerWidth, window.innerHeight] };
    });

    await step('zoom: the wheel on the picture, right click fit / 1:1, a drag moves it', async () => {
        await open('main');
        await pause();
        const stage = document.getElementById('stage');
        const canvas = () => k.host.canvas;
        const rect = () => canvas().getBoundingClientRect();
        const scale = window.devicePixelRatio || 1;
        const middle = (r) => ({ clientX: r.left + r.width / 2, clientY: r.top + r.height / 2 });
        const wheel = (deltaY, point) => canvas().dispatchEvent(
            new WheelEvent('wheel', { deltaY, ...point, bubbles: true, cancelable: true }));
        const rightClick = (point) => canvas().dispatchEvent(
            new MouseEvent('contextmenu', { ...point, button: 2, bubbles: true, cancelable: true }));
        const size = (r) => ({ w: round(r.width, 1), h: round(r.height, 1), x: round(r.left, 1), y: round(r.top, 1) });
        const room = { w: stage.clientWidth, h: stage.clientHeight };
        const fitted = rect();
        check(fitted.width <= room.w + 1 && fitted.height <= room.h + 1 && !stage.classList.contains('pannable'),
              'a file opens fitted', { fitted: size(fitted), room });

        const volume = state.volume;
        wheel(-100, middle(fitted));
        const notch = rect();
        // (By up to a fifth; less where it stops at 1:1 on the way: a window just smaller than the
        // video, 960x540 at 125 % showing 720 rows, stops it 7 % up.)
        check(notch.height > fitted.height + 1, 'a notch up on the picture zooms in', { fitted: size(fitted), notch: size(notch) });
        check(state.volume === volume, 'the wheel on the picture leaves the volume', { volume, now: state.volume });
        wheel(100, middle(notch));
        check(Math.abs(rect().height - fitted.height) < 1, 'a notch down: fitted again (it stops there)', { now: size(rect()) });

        rightClick(middle(rect()));
        const oneToOne = round(rect().height * scale, 1);
        check(Math.abs(oneToOne - state.info.video.height) < 1.5, 'right click: 1:1 (a screen pixel a video pixel)',
              { height: oneToOne, video: state.info.video.height, scale });
        rightClick(middle(rect()));
        check(Math.abs(rect().height - fitted.height) < 1, 'right click again: fitted', { now: size(rect()) });

        // The window in another shape than the video's (resized freely): the picture centred in
        // it, bars beside or above; W gives the window the video's shape again.
        const shape = () => window.innerWidth / window.innerHeight;
        await app.native.fitWindow(4 / 3);
        await waitFor(() => Math.abs(shape() - 4 / 3) < 0.02, 4000, 'the window in 4:3');
        await sleep(100);
        const loose = rect(), around = stage.getBoundingClientRect();
        check(Math.abs(loose.width / loose.height - 16 / 9) < 0.02
              && Math.abs((loose.left + loose.right) - (around.left + around.right)) < 2
              && Math.abs((loose.top + loose.bottom) - (around.top + around.bottom)) < 2 && loose.top - around.top > 10,
              'a 4:3 window: the 16:9 picture keeps its shape, centred, bars above and below',
              { picture: size(loose), stage: size(around) });
        rightClick(middle(rect()));
        rightClick(middle(rect()));
        await sleep(300);
        check(Math.abs(shape() - 4 / 3) < 0.02, 'right clicks (1:1 and back) leave the window as it is', { shape: shape() });
        document.dispatchEvent(new KeyboardEvent('keydown', { key: 'w', bubbles: true, cancelable: true }));
        await waitFor(() => Math.abs(shape() - 16 / 9) < 0.02, 4000, 'the window in the video\'s shape again');
        await sleep(100);
        check(Math.abs(rect().height - stage.getBoundingClientRect().height) < 2,
              'W: the window fitted, the picture filling it', { now: size(rect()) });

        for (let i = 0; i < 20 && rect().width < room.w * 2; i++) wheel(-100, middle(rect()));
        const zoomed = rect();
        check(stage.classList.contains('pannable') && zoomed.left < 0 && zoomed.top < 0 && zoomed.right > room.w,
              'zoomed in: the picture over the whole window, the hand to move it', { zoomed: size(zoomed), room });
        check(canvas().width <= state.info.video.width + 1, 'beyond 1:1 the canvas holds the video\'s own pixels, no more',
              { canvas: canvas().width, video: state.info.video.width });
        // Zoomed past 1:1: its pixels as sharp squares, the page's canvas and a native picture alike.
        await sleep(150);
        const zoomedNative = state.lastMeta.native ? (await app.native.stats()).native : null;
        check(canvas().classList.contains('magnified') && (!zoomedNative || zoomedNative.sharp),
              'zoomed past 1:1: sharp squares (the native picture too)',
              { magnified: canvas().classList.contains('magnified'), native: zoomedNative && zoomedNative.sharp });
        const wasPaused = state.paused;
        const from = middle(zoomed);
        const pointer = (type, dx, dy) => canvas().dispatchEvent(new PointerEvent(type,
            { clientX: from.clientX + dx, clientY: from.clientY + dy, button: 0, pointerId: 1, bubbles: true }));
        pointer('pointerdown', 0, 0);
        pointer('pointermove', 30, 20);
        pointer('pointermove', 60, 40);
        pointer('pointerup', 60, 40);
        canvas().dispatchEvent(new MouseEvent('click', { clientX: from.clientX + 60, clientY: from.clientY + 40, bubbles: true }));
        const moved = rect();
        check(Math.abs(moved.left - zoomed.left - 60) < 1 && Math.abs(moved.top - zoomed.top - 40) < 1,
              'a drag moves the picture with the pointer', { zoomed: size(zoomed), moved: size(moved) });
        await sleep(300);  // (a click plays or pauses after 220 ms)
        check(state.paused === wasPaused, 'the drag is not a click: still paused', { paused: state.paused });

        await open('main');
        check(Math.abs(rect().height - fitted.height) < 1 && !stage.classList.contains('pannable'),
              'a file opened again: fitted', { now: size(rect()) });
        await sleep(150);
        const fittedNative = state.lastMeta.native ? (await app.native.stats()).native : null;
        check(!canvas().classList.contains('magnified') && (!fittedNative || !fittedNative.sharp),
              'fitted: smooth again (the native picture too)',
              { magnified: canvas().classList.contains('magnified'), native: fittedNative && fittedNative.sharp });
        // Beside the picture (where the window leaves room), the wheel is the volume.
        const beside = fitted.left > 4 ? { clientX: 2, clientY: room.h / 2 }
                     : fitted.top > 4 ? { clientX: room.w / 2, clientY: 2 } : null;
        let besideVolume = null;
        if (beside) {
            stage.dispatchEvent(new WheelEvent('wheel', { deltaY: 100, ...beside, bubbles: true, cancelable: true }));
            besideVolume = state.volume;
            check(Math.abs(state.volume - (volume - 1.5)) < 0.01, 'beside the picture the wheel is the volume',
                  { volume, now: state.volume });
            k.setVolume(volume, state.muted);
        }
        // A video smaller than the window, fitted: larger than its own pixels, drawn smooth at the
        // screen's (not as squares: that is for zooming in).
        await open('four3');
        await pause();
        await sleep(150);
        const small = rect();
        check(small.height * scale > state.info.video.height * 1.5 && !canvas().classList.contains('magnified')
              && Math.abs(canvas().height - small.height * scale) < 2,
              'a small video fitted larger than itself: smooth, at the screen\'s pixels',
              { shown: round(small.height * scale), video: state.info.video.height, canvas: canvas().height,
                magnified: canvas().classList.contains('magnified') });
        return { fitted: size(fitted), notch: size(notch), oneToOne, zoomed: size(zoomed), moved: size(moved),
                 besideVolume, room, zoomedNative: zoomedNative && zoomedNative.sharp, smallFitted: round(small.height * scale) };
    });

    await step('a file that isn\'t media', async () => {
        await open('main');
        let message = null;
        const off = (e) => { message = e.message; };
        app.on('error', off);
        await k.openFile(clips.broken);
        await waitFor(() => message !== null, 4000, 'the error');
        app.off('error', off);
        check(state.info === null && document.body.classList.contains('empty'), 'back to the empty player');
        // The opening screen's controls: shown when the pointer moves, gone once it has rested
        // (the pointer itself stays).
        const body = document.body, controls = document.getElementById('controls');
        document.dispatchEvent(new PointerEvent('pointermove', { bubbles: true }));
        check(!body.classList.contains('idle') && getComputedStyle(controls).pointerEvents !== 'none',
              'the pointer moved on the opening screen: the controls show');
        await waitFor(() => body.classList.contains('idle'), 4000, 'the controls to go again');
        check(getComputedStyle(controls).pointerEvents === 'none' && getComputedStyle(body).cursor !== 'none',
              'rested: the controls are out of the way, the pointer stays');
        return { message };
    });

    await step('stress: scrubbing and switching files', async () => {
        await open('main');
        k.setPaused(false);
        for (let i = 0; i < 30; i++) {
            k.seek(Math.random() * 7.5, false);
            await sleep(20);
        }
        await k.seek(2, true);
        const names = ['ten', 'main', 'tone', 'prores', 'main'];
        for (const name of names) {
            k.openFile(clips[name]);
            await sleep(50);
        }
        await waitFor(() => state.info && state.info.path === clips.main && state.drawnSerial === state.serial, 6000, 'the last file');
        k.setPaused(false);
        await sleep(800);
        const sync = await measureSync(1200);
        check(sync.fps > 22 && Math.abs(sync.avgMs) < 6 && Math.abs(sync.clockRate - 1) < 0.05, 'playing normally after it', sync);
        return sync;
    });

    // --- The report ---
    const passed = steps.every((s) => s.ok);
    const lines = [`KAAPlay ${report.version} self-test: ${passed ? 'PASSED' : 'FAILED'} (${steps.filter((s) => s.ok).length}/${steps.length} steps)`, ''];
    for (const s of steps) {
        lines.push(`${s.ok ? 'pass' : 'FAIL'}  ${s.name} (${s.ms} ms)${s.ok ? '' : `: ${s.error}`}`);
        if (!s.ok && s.details) lines.push(`      ${JSON.stringify(s.details).slice(0, 400)}`);
    }
    report.passed = passed;
    report.summary = `${lines.join('\n')}\n`;
    await app.native.testFinish(report);
}
