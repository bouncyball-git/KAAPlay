// The sound output, on the audio rendering thread. It plays the stereo chunks C++ decoded and
// reports which media time it is playing: the clock the pictures follow (see audio.js).
//
// Messages in:  {type:'chunk', id, s, pts, rate, data}  interleaved stereo Float32Array, its first
//                                                       sample at media time pts; at another speed
//                                                       than 1 each sample is `rate` samples of media
//               {type:'flush', s, start}                drop everything; serial s starts at `start`
//               {type:'play'} / {type:'pause'}
// Messages out: {type:'consumed', id}                   a chunk has been played (or dropped)
//               {type:'clock', s, frame, pts, rate, moving, queued}
//                   the sample rendered at context frame `frame` has media time `pts`; while
//                   `moving`, media time goes on from there at `rate` × the context's, otherwise it
//                   stops at pts (paused, or nothing to play)

const GAP = 0.03;          // a chunk this much later than expected: play silence until it is due
const REPORT_EVERY = 8;    // blocks (of 128 frames) between clock reports while playing

class KaaOutput extends AudioWorkletProcessor {
    constructor() {
        super();
        this.queue = [];       // {id, pts, rate, data, frames, pos}
        this.serial = -1;
        this.playing = false;  // asked to play
        this.nextPts = 0;      // media time of the next sample out
        this.rate = 1;
        this.wasMoving = false;
        this.blocks = 0;
        this.port.onmessage = (event) => this.onMessage(event.data);
    }

    onMessage(message) {
        switch (message.type) {
            case 'chunk':
                if (message.s !== this.serial) {
                    this.port.postMessage({ type: 'consumed', id: message.id });
                    return;
                }
                this.queue.push({ id: message.id, pts: message.pts, rate: message.rate || 1, data: message.data,
                                  frames: message.data.length / 2, pos: 0 });
                break;
            case 'flush':
                for (const chunk of this.queue) this.port.postMessage({ type: 'consumed', id: chunk.id });
                this.queue = [];
                this.serial = message.s;
                this.nextPts = message.start;
                this.report(currentFrame, this.nextPts, false, true);
                this.wasMoving = false;
                break;
            case 'play':
                this.playing = true;
                break;
            case 'pause':
                this.playing = false;
                break;
        }
    }

    // `flushed`: nothing of this serial has played yet, so its time is `pts` itself (not the
    // sound still on its way to the speakers).
    report(frame, pts, moving, flushed = false) {
        this.port.postMessage({ type: 'clock', s: this.serial, frame, pts, rate: this.rate, moving, flushed,
                                queued: this.queue.length });
    }

    process(inputs, outputs) {
        const output = outputs[0];
        const left = output[0];
        const right = output[1] || output[0];
        const n = left.length;
        const startFrame = currentFrame;
        let written = 0;
        let blockPts = null;

        while (this.playing && written < n && this.queue.length) {
            const chunk = this.queue[0];
            this.rate = chunk.rate;
            const chunkPts = chunk.pts + (chunk.pos / sampleRate) * chunk.rate;
            if (chunkPts > this.nextPts + GAP * chunk.rate) {
                // A gap in the sound (it starts later than the pictures, or the file skips): the
                // clock goes on through silence, which the output already holds.
                if (blockPts === null) blockPts = this.nextPts;
                const silence = Math.min(n - written, Math.ceil(((chunkPts - this.nextPts) / chunk.rate) * sampleRate));
                written += silence;
                this.nextPts += (silence / sampleRate) * chunk.rate;
                continue;
            }
            if (blockPts === null) blockPts = chunkPts;
            const take = Math.min(n - written, chunk.frames - chunk.pos);
            const data = chunk.data;
            let p = chunk.pos * 2;
            for (let i = written, end = written + take; i < end; i++) {
                left[i] = data[p++];
                right[i] = data[p++];
            }
            written += take;
            chunk.pos += take;
            this.nextPts = chunk.pts + (chunk.pos / sampleRate) * chunk.rate;
            if (chunk.pos >= chunk.frames) {
                this.queue.shift();
                this.port.postMessage({ type: 'consumed', id: chunk.id });
            }
        }

        if (written > 0 && (!this.wasMoving || ++this.blocks % REPORT_EVERY === 0)) {
            this.report(startFrame, blockPts, true);
        }
        const moving = written === n;
        if (!moving && (this.wasMoving || written > 0)) {
            // Paused, or ran out of sound part-way: time stops where the sound did.
            this.report(startFrame + written, this.nextPts, false);
        }
        this.wasMoving = moving;
        return true;
    }
}

registerProcessor('kaa-output', KaaOutput);
