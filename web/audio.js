// The page's sound: an AudioContext with the worklet (audio-worklet.js), then the volume (a gain,
// up to a little above 0 dB), the meters' tap, and the mute (silent, muted):
//   worklet -> volume -> meters' analysers
//                     -> mute -> speakers
// It is also the master clock: time() is the media time of the sample being heard right now.

export class AudioOutput {
    constructor() {
        this.context = new AudioContext({ latencyHint: 'playback' });
        this.gain = this.context.createGain();      // the volume
        this.mute = this.context.createGain();      // 0 while muted or silent
        this.gain.connect(this.mute);
        this.mute.connect(this.context.destination);
        this.node = null;
        this.serial = -1;
        this.clock = null;          // the worklet's latest report
        this.pending = new Map();   // chunk id -> { resolve, s }: C++'s slot, held until played
        this.nextId = 1;
        this.ready = this.context.audioWorklet.addModule('/audio-worklet.js').then(() => {
            this.node = new AudioWorkletNode(this.context, 'kaa-output', {
                numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2],
            });
            this.node.port.onmessage = (event) => this.onMessage(event.data);
            this.node.connect(this.gain);
            // The meters' tap: each channel into an analyser, after the volume (a boost above 0 dB
            // shows there, and clips), before the mute.
            const splitter = this.context.createChannelSplitter(2);
            this.gain.connect(splitter);
            this.analysers = [0, 1].map((channel) => {
                const analyser = this.context.createAnalyser();
                analyser.fftSize = 1024;
                splitter.connect(analyser, channel);
                return analyser;
            });
            this.samples = new Float32Array(1024);
        });
        this.ready.catch((err) => console.error('KAAPlay: no audio output', err));
    }

    get sampleRate() { return this.context.sampleRate; }

    // Sends a message to the worklet, in order with every other one, once it is loaded.
    post(message, transfer = []) {
        if (this.node) this.node.port.postMessage(message, transfer);
        else this.ready.then(() => this.node.port.postMessage(message, transfer));
    }

    onMessage(message) {
        if (message.type === 'consumed') {
            const entry = this.pending.get(message.id);
            if (entry) {
                this.pending.delete(message.id);
                entry.resolve();
            }
        } else if (message.type === 'clock') {
            this.clock = message;
        }
    }

    // One chunk from C++'s "audio" stream. The promise settles once the chunk has been played,
    // which hands C++ its slot back: the slots in flight bound how far ahead decoding runs.
    async push(bytes, meta) {
        await this.ready;
        if (meta.s !== this.serial) return;
        const count = meta.n * 2;
        const source = bytes.byteOffset % 4 === 0
            ? new Float32Array(bytes.buffer, bytes.byteOffset, count)
            : new Float32Array(bytes.slice(0, count * 4).buffer);
        const data = new Float32Array(count);
        data.set(source);
        const id = this.nextId++;
        return new Promise((resolve) => {
            this.pending.set(id, { resolve, s: meta.s });
            this.post({ type: 'chunk', id, s: meta.s, pts: meta.pts, rate: meta.rate || 1, data }, [data.buffer]);
        });
    }

    // A new serial (a file opened, a seek): what is queued goes, and time starts at `start`.
    flush(serial, start) {
        this.serial = serial;
        for (const [id, entry] of this.pending) {
            if (entry.s < serial) {
                this.pending.delete(id);
                entry.resolve();
            }
        }
        this.clock = null;
        this.post({ type: 'flush', s: serial, start });
    }

    play() {
        if (this.context.state !== 'running') this.context.resume().catch(() => {});
        this.post({ type: 'play' });
    }

    pause() { this.post({ type: 'pause' }); }

    // Silent: nothing is heard whatever the volume (KAAPlay --mute, the self-test); the meters
    // still measure, the clock still runs. Silent until the app has said (configure).
    setSilent(on) {
        this.silent = on;
        this.setVolume(this.volume ?? 1, this.muted ?? false);
    }

    // `gain`: the volume as an amplitude factor (1 is 0 dB; above 1 a boost); muted: none heard.
    setVolume(gain, muted) {
        this.volume = gain;
        this.muted = muted;
        const now = this.context.currentTime;
        this.gain.gain.setTargetAtTime(gain, now, 0.015);
        this.mute.gain.setTargetAtTime(muted || this.silent !== false ? 0 : 1, now, 0.015);
    }

    // The context time of the sample being heard now.
    audibleTime() {
        const context = this.context;
        const stamp = context.getOutputTimestamp ? context.getOutputTimestamp() : null;
        if (stamp && stamp.performanceTime > 0) {
            if (context.state !== 'running') return stamp.contextTime;
            const since = Math.min((performance.now() - stamp.performanceTime) / 1000, 0.25);
            return stamp.contextTime + Math.max(0, since);
        }
        return context.currentTime - (context.outputLatency || 0) - (context.baseLatency || 0);
    }

    // The media time being heard, or null before the worklet has reported for this serial.
    time() {
        const clock = this.clock;
        if (!clock || clock.s !== this.serial) return null;
        if (clock.flushed) return clock.pts;
        const elapsed = (this.audibleTime() - clock.frame / this.context.sampleRate) * (clock.rate || 1);
        return clock.pts + (clock.moving ? elapsed : Math.min(elapsed, 0));
    }

    // Whether the media time moves now (playing, and sound to play).
    moving() { return !!this.clock && this.clock.s === this.serial && this.clock.moving; }

    // The peak level of each channel just played, 0..1: [left, right].
    levels() {
        if (!this.analysers) return [0, 0];
        return this.analysers.map((analyser) => {
            analyser.getFloatTimeDomainData(this.samples);
            let peak = 0;
            for (let i = 0; i < this.samples.length; i++) {
                const v = Math.abs(this.samples[i]);
                if (v > peak) peak = v;
            }
            return peak;
        });
    }

    // Played to the end of what it was given.
    drained() {
        const clock = this.clock;
        return !!clock && clock.s === this.serial && !clock.moving && clock.queued === 0;
    }

    // How long a sample takes from the worklet to the speakers, in seconds.
    latency() { return (this.context.outputLatency || 0) + (this.context.baseLatency || 0); }

    queuedChunks() { return this.pending.size; }
}
