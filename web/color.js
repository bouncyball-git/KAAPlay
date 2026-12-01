// Y'CbCr to RGB for both renderers: the picture's matrix (BT.601, 709, 2020) and range (limited
// or full) at its bit depth.

const COEFFICIENTS = { 601: [0.299, 0.114], 709: [0.2126, 0.0722], 2020: [0.2627, 0.0593] };

// A column-major 3×3 matrix and an offset that take sampled YUV (each 0..1 of `depth` bits) to
// RGB 0..1: rgb = matrix × (yuv − offset).
export function yuvToRgb(matrix, fullRange, depth) {
    const [kr, kb] = COEFFICIENTS[matrix] || COEFFICIENTS[709];
    const kg = 1 - kr - kb;
    const max = 2 ** depth - 1;
    const unit = 2 ** (depth - 8);
    const yOffset = fullRange ? 0 : (16 * unit) / max;
    const yRange = fullRange ? 1 : (219 * unit) / max;
    const cOffset = (128 * unit) / max;
    const cRange = fullRange ? 1 : (224 * unit) / max;
    const y = 1 / yRange;
    const c = 1 / cRange;
    return {
        matrix: new Float32Array([
            y, y, y,                                             // from Y
            0, (-2 * kb * (1 - kb)) / kg * c, 2 * (1 - kb) * c,  // from U (Cb)
            2 * (1 - kr) * c, (-2 * kr * (1 - kr)) / kg * c, 0,  // from V (Cr)
        ]),
        offset: new Float32Array([yOffset, cOffset, cOffset]),
    };
}

// A bitmap subtitle from a video slot (C++ packs it after the picture: each rectangle's palette
// indices, then its 256 RGBA colours) as RGBA rectangles of its own, so the slot can go back.
// null: the subtitle shown so far ends.
export function decodeBitmapSubtitle(bytes, sub) {
    if (!sub) return null;
    const rects = sub.rects.map((r) => {
        const indices = new Uint8Array(bytes.buffer, bytes.byteOffset + r.o, r.w * r.h);
        const palette = new Uint8Array(bytes.buffer, bytes.byteOffset + r.p, 1024);
        const rgba = new Uint8ClampedArray(r.w * r.h * 4);
        for (let i = 0; i < indices.length; i++) {
            const c = indices[i] * 4;
            rgba[i * 4] = palette[c];
            rgba[i * 4 + 1] = palette[c + 1];
            rgba[i * 4 + 2] = palette[c + 2];
            rgba[i * 4 + 3] = palette[c + 3];
        }
        return { x: r.x, y: r.y, w: r.w, h: r.h, rgba };
    });
    return { id: sub.id, width: sub.cw, height: sub.ch, rects };
}
