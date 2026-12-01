// The picture without a GPU: YUV to RGB in JavaScript into a 2D canvas of the picture's own size,
// scaled onto the page's canvas. Used when WebGL2 isn't there, or the GPU was lost three times
// within a minute (renderer-host.js). Slower (a 1080p picture costs tens of milliseconds), but
// the same colours: the same matrix as the GPU's (color.js).

import { yuvToRgb } from './color.js';

export class CpuRenderer {
    constructor(canvas) {
        this.kind = 'cpu';
        this.canvas = canvas;
        this.context = canvas.getContext('2d');  // transparent over a native picture
        this.frame = document.createElement('canvas');
        this.frameContext = this.frame.getContext('2d', { alpha: false });
        this.overlay = document.createElement('canvas');
        this.overlayContext = this.overlay.getContext('2d');
        this.image = null;
        this.hasPicture = false;
        this.hasSubtitle = false;
        this.lost = false;
    }

    get norm16() { return true; }  // 16-bit samples are just numbers here

    upload(bytes, meta) {
        const { w, h, cw, ch, planes, bps } = meta;
        if (!this.image || this.image.width !== w || this.image.height !== h) {
            this.image = new ImageData(w, h);
            this.frame.width = w;
            this.frame.height = h;
        }
        const samples = bps === 2
            ? new Uint16Array(bytes.buffer, bytes.byteOffset, bytes.byteLength >> 1)
            : new Uint8Array(bytes.buffer, bytes.byteOffset, bytes.byteLength);
        const max = bps === 2 ? 65535 : 255;
        const unit = (meta.scale || 1) / max;
        const { matrix: m, offset } = yuvToRgb(meta.matrix, meta.full, meta.depth);
        const lumaSize = w * h;
        const chromaSize = cw * ch;
        const sx = cw / w;
        const sy = ch / h;
        const out = this.image.data;
        for (let y = 0; y < h; y++) {
            const cy = Math.min(ch - 1, Math.floor(y * sy));
            for (let x = 0; x < w; x++) {
                const cx = Math.min(cw - 1, Math.floor(x * sx));
                let u;
                let v;
                if (planes === 3) {
                    u = samples[lumaSize + cy * cw + cx];
                    v = samples[lumaSize + chromaSize + cy * cw + cx];
                } else {
                    const at = lumaSize + (cy * cw + cx) * 2;
                    u = samples[at];
                    v = samples[at + 1];
                }
                const Y = samples[y * w + x] * unit - offset[0];
                const U = u * unit - offset[1];
                const V = v * unit - offset[2];
                const o = (y * w + x) * 4;
                out[o] = (m[0] * Y + m[3] * U + m[6] * V) * 255 + 0.5;
                out[o + 1] = (m[1] * Y + m[4] * U + m[7] * V) * 255 + 0.5;
                out[o + 2] = (m[2] * Y + m[5] * U + m[8] * V) * 255 + 0.5;
                out[o + 3] = 255;
            }
        }
        this.frameContext.putImageData(this.image, 0, 0);
        this.hasPicture = true;
        this.native = false;
    }

    // As WebGLRenderer.showNative: only the subtitle is drawn, on transparent.
    showNative() {
        this.hasPicture = true;
        this.native = true;
    }

    setSubtitle(subtitle) {
        this.hasSubtitle = !!(subtitle && subtitle.rects.length);
        if (!this.hasSubtitle) return;
        this.overlay.width = subtitle.width;
        this.overlay.height = subtitle.height;
        this.overlayContext.clearRect(0, 0, subtitle.width, subtitle.height);
        for (const r of subtitle.rects) this.overlayContext.putImageData(new ImageData(r.rgba, r.w, r.h), r.x, r.y);
    }

    paint(context, width, height) {
        context.imageSmoothingEnabled = true;
        context.imageSmoothingQuality = 'high';
        if (this.native) {
            context.clearRect(0, 0, width, height);
        } else {
            context.fillStyle = '#000';
            context.fillRect(0, 0, width, height);
            if (!this.hasPicture) return;
            context.drawImage(this.frame, 0, 0, width, height);
        }
        if (this.hasSubtitle) context.drawImage(this.overlay, 0, 0, width, height);
    }

    draw() { this.paint(this.context, this.canvas.width, this.canvas.height); }

    // As WebGLRenderer.readback: RGBA rows bottom first.
    readback(width, height, out) {
        const scratch = document.createElement('canvas');
        scratch.width = width;
        scratch.height = height;
        const context = scratch.getContext('2d', { alpha: this.native, willReadFrequently: true });
        this.paint(context, width, height);
        const rows = context.getImageData(0, 0, width, height).data;
        if (this.native) {  // premultiplied, as WebGL's
            for (let i = 0; i < rows.length; i += 4) {
                const a = rows[i + 3] / 255;
                rows[i] *= a;
                rows[i + 1] *= a;
                rows[i + 2] *= a;
            }
        }
        const stride = width * 4;
        for (let y = 0; y < height; y++) {
            out.set(rows.subarray((height - 1 - y) * stride, (height - y) * stride), y * stride);
        }
    }

    clear() {
        this.hasPicture = false;
        this.native = false;
        this.hasSubtitle = false;
        this.draw();
    }
}
