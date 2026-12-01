// Which renderer draws the picture, and what happens when the GPU is lost.
//
// WebGL2 first. When the GPU is lost (a driver crash or update, too many contexts), the browser
// may give it back: the renderer sets itself up again and the player sends the picture again.
// Lost three times within a minute, or never back within 3 seconds, or no WebGL2 at all: the CPU
// renderer from then on. A canvas that had a WebGL context can't get a 2D one, so switching puts
// a new canvas in its place.

import { CpuRenderer } from './renderer-cpu.js';
import { WebGLRenderer } from './renderer.js';

const LOSSES = 3;
const WINDOW_MS = 60000;
const RESTORE_MS = 3000;

export class RendererHost {
    // onChange(reason): the picture must be sent again ('restored', 'cpu'); onNotice(text).
    constructor(canvas, { onChange, onNotice } = {}) {
        this.canvas = canvas;
        this.onChange = onChange || (() => {});
        this.onNotice = onNotice || (() => {});
        this.losses = [];
        this.restoreTimer = 0;
        this.renderer = null;
        try {
            this.renderer = this.makeWebGL(canvas);
        } catch (err) {
            console.warn('KAAPlay: no WebGL2, drawing on the CPU', err);
            this.renderer = new CpuRenderer(canvas);
        }
    }

    get kind() { return this.renderer.kind; }
    get norm16() { return this.renderer.norm16; }

    makeWebGL(canvas) {
        return new WebGLRenderer(canvas, {
            onLost: () => this.lost(),
            onRestored: () => {
                clearTimeout(this.restoreTimer);
                this.onNotice('The graphics card is back');
                this.onChange('restored');
            },
        });
    }

    lost() {
        const now = performance.now();
        this.losses = this.losses.filter((t) => now - t < WINDOW_MS);
        this.losses.push(now);
        if (this.losses.length >= LOSSES) {
            this.use('cpu', 'The graphics card was lost again: drawing without it from now on');
            return;
        }
        this.onNotice('The graphics card was lost; waiting for it to come back…');
        clearTimeout(this.restoreTimer);
        this.restoreTimer = setTimeout(() => {
            if (this.renderer.lost) this.use('cpu', 'The graphics card didn\'t come back: drawing without it');
        }, RESTORE_MS);
    }

    // Switches renderer ('cpu' or 'webgl'), on a new canvas in the old one's place.
    use(kind, notice) {
        clearTimeout(this.restoreTimer);
        const fresh = document.createElement('canvas');
        fresh.id = this.canvas.id;
        fresh.className = this.canvas.className;
        fresh.style.cssText = this.canvas.style.cssText;
        fresh.width = this.canvas.width;
        fresh.height = this.canvas.height;
        this.canvas.replaceWith(fresh);
        this.canvas = fresh;
        this.renderer = kind === 'cpu' ? new CpuRenderer(fresh) : this.makeWebGL(fresh);
        if (kind === 'webgl') this.losses = [];
        if (notice) this.onNotice(notice);
        this.onChange(kind);
    }
}
