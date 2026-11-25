// The page's sound: an AudioContext with the worklet (audio-worklet.js) and a gain for volume.
// It is also the master clock: time() is the media time of the sample being heard right now.

export class AudioOutput {
    constructor() {
        this.context = new AudioContext({ latencyHint: 'playback' });
        this.gain = this.context.createGain();
        this.gain.connect(this.context.destination);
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
            this.post({ type: 'chunk', id, s: meta.s, pts: meta.pts, data }, [data.buffer]);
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

    setVolume(volume, muted) {
        // Perceived loudness grows about with the square of the amplitude.
        const value = muted ? 0 : volume * volume;
        this.gain.gain.setTargetAtTime(value, this.context.currentTime, 0.015);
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
        const elapsed = this.audibleTime() - clock.frame / this.context.sampleRate;
        return clock.pts + (clock.moving ? elapsed : Math.min(elapsed, 0));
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
