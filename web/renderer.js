// Draws C++'s YUV pictures with WebGL2: each plane is a texture, and the shader turns YUV into
// RGB with the picture's own matrix (BT.601, 709 or 2020) and range (limited or full). A bitmap
// subtitle is a second texture blended over it.
//
// A picture's slot holds its planes one after another, rows without padding:
//   planes 3: Y (w × h), U (cw × ch), V (cw × ch)
//   planes 2: Y (w × h), UV interleaved (cw × ch, two samples each)  (NV12, P010)
// bps 1: 8-bit samples; bps 2: 16-bit, sampled through EXT_texture_norm16.
//
// The GPU can be lost (a driver update or crash, too many contexts): everything is made again
// when it comes back (setUp); until then nothing is drawn (renderer-host.js decides what next).

import { yuvToRgb } from './color.js';

const VERTEX = `#version 300 es
out vec2 vUv;
void main() {
    vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));
    vUv = vec2(p.x * 0.5, 1.0 - p.y * 0.5);  // row 0 of the picture is its top
    gl_Position = vec4(p - 1.0, 0.0, 1.0);
}`;

const PICTURE = `#version 300 es
precision highp float;
uniform sampler2D uY;
uniform sampler2D uU;
uniform sampler2D uV;
uniform bool uSemiPlanar;
uniform float uScale;
uniform vec3 uOffset;
uniform mat3 uMatrix;
uniform int uTransfer;   // 0 SDR, 1 PQ, 2 HLG: tone mapped to SDR
uniform float uPeak;     // the source's peak, nits
in vec2 vUv;
out vec4 color;

// HDR to SDR as C++'s native output does it (src/native_hdr_windows.cpp): BT.2390's EETF on the
// brightness in PQ down to SDR white (203 nits), BT.2020 to 709, BT.1886.
const float M1 = 2610.0 / 16384.0;
const float M2 = 2523.0 / 4096.0 * 128.0;
const float C1 = 3424.0 / 4096.0;
const float C2 = 2413.0 / 4096.0 * 32.0;
const float C3 = 2392.0 / 4096.0 * 32.0;
const float WHITE = 203.0;
const vec3 LUMA2020 = vec3(0.2627, 0.6780, 0.0593);
vec3 pqToLinear(vec3 e) {
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / M2));
    return pow(max(p - C1, 0.0) / (C2 - C3 * p), vec3(1.0 / M1));
}
float linearToPq(float y) {
    float p = pow(clamp(y, 0.0, 1.0), M1);
    return pow((C1 + C2 * p) / (1.0 + C3 * p), M2);
}
vec3 hlgToNits(vec3 e) {
    const float a = 0.17883277, b = 0.28466892, c = 0.55991073;
    vec3 s = mix((exp((e - c) / a) + b) / 12.0, e * e / 3.0, vec3(lessThanEqual(e, vec3(0.5))));
    return uPeak * pow(max(dot(s, LUMA2020), 1e-6), 0.2) * s;
}
vec3 toSdr(vec3 e) {
    vec3 nits = uTransfer == 2 ? hlgToNits(e) : pqToLinear(e) * 10000.0;
    float l = dot(nits, LUMA2020);
    float srcPq = linearToPq(uPeak / 10000.0);
    float maxLum = linearToPq(WHITE / 10000.0) / srcPq;
    if (l > 1e-4 && maxLum < 1.0) {
        float e1 = min(linearToPq(l / 10000.0) / srcPq, 1.0);
        float ks = 1.5 * maxLum - 0.5;
        float e2 = e1;
        if (e1 > ks) {
            float t = (e1 - ks) / (1.0 - ks);
            float t2 = t * t, t3 = t2 * t;
            e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks + (t3 - 2.0 * t2 + t) * (1.0 - ks) + (-2.0 * t3 + 3.0 * t2) * maxLum;
        }
        nits *= pqToLinear(vec3(e2 * srcPq)).x * 10000.0 / l;
    }
    vec3 rel = nits / WHITE;
    vec3 rgb = vec3(dot(vec3(1.6605, -0.5876, -0.0728), rel),
                    dot(vec3(-0.1246, 1.1329, -0.0083), rel),
                    dot(vec3(-0.0182, -0.1006, 1.1187), rel));
    float y = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    float lo = min(rgb.r, min(rgb.g, rgb.b));
    if (lo < 0.0 && y > 0.0) rgb = y + (rgb - y) * (y / (y - lo));
    return pow(clamp(rgb, 0.0, 1.0), vec3(1.0 / 2.4));
}

void main() {
    float y = texture(uY, vUv).r;
    vec2 c = uSemiPlanar ? texture(uU, vUv).rg : vec2(texture(uU, vUv).r, texture(uV, vUv).r);
    vec3 yuv = vec3(y, c) * uScale - uOffset;
    vec3 rgb = clamp(uMatrix * yuv, 0.0, 1.0);
    color = vec4(uTransfer > 0 ? toSdr(rgb) : rgb, 1.0);
}`;

const OVERLAY = `#version 300 es
precision mediump float;
uniform sampler2D uOverlay;
in vec2 vUv;
out vec4 color;
void main() { color = texture(uOverlay, vUv); }`;

export class WebGLRenderer {
    constructor(canvas, { onLost, onRestored } = {}) {
        this.kind = 'webgl';
        this.canvas = canvas;
        const gl = canvas.getContext('webgl2', {
            // Transparent where nothing is drawn: a native picture (C++'s, under the page) shows
            // through, only the subtitle drawn over it.
            alpha: true, antialias: false, depth: false, stencil: false,
            premultipliedAlpha: true, powerPreference: 'high-performance',
        });
        if (!gl) throw new Error('WebGL2 is not available');
        this.gl = gl;
        this.lost = false;
        canvas.addEventListener('webglcontextlost', (event) => {
            event.preventDefault();  // so it can be restored
            this.lost = true;
            if (onLost) onLost();
        });
        canvas.addEventListener('webglcontextrestored', () => {
            this.setUp();
            this.lost = false;
            if (onRestored) onRestored();
        });
        this.setUp();
    }

    get norm16() { return !!this.norm16Ext; }

    // Programs, buffers and state: at the start and again after the context comes back.
    setUp() {
        const gl = this.gl;
        this.norm16Ext = gl.getExtension('EXT_texture_norm16');
        const compile = (type, source) => {
            const shader = gl.createShader(type);
            gl.shaderSource(shader, source);
            gl.compileShader(shader);
            if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(shader));
            return shader;
        };
        const link = (fragment, names) => {
            const program = gl.createProgram();
            gl.attachShader(program, compile(gl.VERTEX_SHADER, VERTEX));
            gl.attachShader(program, compile(gl.FRAGMENT_SHADER, fragment));
            gl.linkProgram(program);
            if (!gl.getProgramParameter(program, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(program));
            const uniforms = {};
            for (const name of names) uniforms[name] = gl.getUniformLocation(program, name);
            return { program, uniforms };
        };
        this.picture = link(PICTURE, ['uY', 'uU', 'uV', 'uSemiPlanar', 'uScale', 'uOffset', 'uMatrix', 'uTransfer', 'uPeak']);
        this.overlay = link(OVERLAY, ['uOverlay']);
        gl.useProgram(this.picture.program);
        gl.uniform1i(this.picture.uniforms.uY, 0);
        gl.uniform1i(this.picture.uniforms.uU, 1);
        gl.uniform1i(this.picture.uniforms.uV, 2);
        gl.useProgram(this.overlay.program);
        gl.uniform1i(this.overlay.uniforms.uOverlay, 3);
        gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
        gl.pixelStorei(gl.PACK_ALIGNMENT, 1);
        gl.bindVertexArray(gl.createVertexArray());

        this.textures = [];
        this.planes = [];
        this.layoutKey = '';
        this.colorKey = '';
        this.hasPicture = false;
        this.subtitleTexture = null;
        this.subtitleSize = '';
        this.hasSubtitle = false;
        this.framebuffer = null;
        this.target = null;
        this.targetSize = '';
    }

    // Makes textures for a new picture layout (size, planes, sample size).
    allocate(meta) {
        const gl = this.gl;
        for (const texture of this.textures) gl.deleteTexture(texture);
        const sixteen = meta.bps === 2;
        const plane = (width, height, components) => ({
            width, height, components,
            internal: sixteen ? (components === 1 ? this.norm16Ext.R16_EXT : this.norm16Ext.RG16_EXT)
                              : (components === 1 ? gl.R8 : gl.RG8),
            format: components === 1 ? gl.RED : gl.RG,
            type: sixteen ? gl.UNSIGNED_SHORT : gl.UNSIGNED_BYTE,
            bytes: width * height * components * meta.bps,
        });
        this.planes = meta.planes === 3
            ? [plane(meta.w, meta.h, 1), plane(meta.cw, meta.ch, 1), plane(meta.cw, meta.ch, 1)]
            : [plane(meta.w, meta.h, 1), plane(meta.cw, meta.ch, 2)];
        this.textures = this.planes.map((p, unit) => {
            const texture = gl.createTexture();
            gl.activeTexture(gl.TEXTURE0 + unit);
            gl.bindTexture(gl.TEXTURE_2D, texture);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
            gl.texStorage2D(gl.TEXTURE_2D, 1, p.internal, p.width, p.height);
            return texture;
        });
        gl.useProgram(this.picture.program);
        gl.uniform1i(this.picture.uniforms.uSemiPlanar, meta.planes === 2 ? 1 : 0);
    }

    // Copies a picture into the textures. The slot can be handed back as soon as this returns.
    upload(bytes, meta) {
        if (this.lost) return;
        const gl = this.gl;
        if (meta.bps === 2 && !this.norm16Ext) throw new Error('16-bit picture without EXT_texture_norm16');
        const layoutKey = `${meta.w}x${meta.h}:${meta.cw}x${meta.ch}:${meta.planes}:${meta.bps}`;
        if (layoutKey !== this.layoutKey) {
            this.allocate(meta);
            this.layoutKey = layoutKey;
        }
        gl.useProgram(this.picture.program);
        const colorKey = `${meta.matrix}:${meta.full}:${meta.depth}:${meta.scale}:${meta.trc}:${meta.peak}`;
        if (colorKey !== this.colorKey) {
            const { matrix, offset } = yuvToRgb(meta.matrix, meta.full, meta.depth);
            gl.uniformMatrix3fv(this.picture.uniforms.uMatrix, false, matrix);
            gl.uniform3fv(this.picture.uniforms.uOffset, offset);
            gl.uniform1f(this.picture.uniforms.uScale, meta.scale);
            gl.uniform1i(this.picture.uniforms.uTransfer, meta.trc === 'pq' ? 1 : meta.trc === 'hlg' ? 2 : 0);
            gl.uniform1f(this.picture.uniforms.uPeak, meta.peak || 1000);
            this.colorKey = colorKey;
        }
        let offset = bytes.byteOffset;
        this.planes.forEach((p, unit) => {
            const view = p.type === gl.UNSIGNED_SHORT
                ? new Uint16Array(bytes.buffer, offset, p.bytes / 2)
                : new Uint8Array(bytes.buffer, offset, p.bytes);
            gl.activeTexture(gl.TEXTURE0 + unit);
            gl.bindTexture(gl.TEXTURE_2D, this.textures[unit]);
            gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, p.width, p.height, p.format, p.type, view);
            offset += p.bytes;
        });
        this.hasPicture = true;
        this.native = false;
    }

    // The picture is C++'s, drawn natively under the page: the canvas stays transparent but for
    // the subtitle.
    showNative() {
        this.hasPicture = true;
        this.native = true;
    }

    // The bitmap subtitle over the picture (decodeBitmapSubtitle's), or null for none.
    setSubtitle(subtitle) {
        if (this.lost) return;
        const gl = this.gl;
        this.hasSubtitle = !!(subtitle && subtitle.rects.length);
        if (!this.hasSubtitle) return;
        const size = `${subtitle.width}x${subtitle.height}`;
        gl.activeTexture(gl.TEXTURE3);
        if (size !== this.subtitleSize) {
            if (this.subtitleTexture) gl.deleteTexture(this.subtitleTexture);
            this.subtitleTexture = gl.createTexture();
            gl.bindTexture(gl.TEXTURE_2D, this.subtitleTexture);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
            gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, subtitle.width, subtitle.height);
            this.subtitleSize = size;
            this.clearPixels = new Uint8Array(subtitle.width * subtitle.height * 4);
        }
        gl.bindTexture(gl.TEXTURE_2D, this.subtitleTexture);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, subtitle.width, subtitle.height, gl.RGBA, gl.UNSIGNED_BYTE, this.clearPixels);
        for (const r of subtitle.rects) {
            const x = Math.max(0, Math.min(r.x, subtitle.width - r.w));
            const y = Math.max(0, Math.min(r.y, subtitle.height - r.h));
            if (r.w > subtitle.width || r.h > subtitle.height) continue;
            gl.texSubImage2D(gl.TEXTURE_2D, 0, x, y, r.w, r.h, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(r.rgba.buffer));
        }
    }

    render(width, height) {
        const gl = this.gl;
        gl.viewport(0, 0, width, height);
        if (!this.hasPicture || this.native) {
            gl.clearColor(0, 0, 0, this.hasPicture ? 0 : 1);
            gl.clear(gl.COLOR_BUFFER_BIT);
            if (!this.hasPicture) return;
        } else {
            gl.useProgram(this.picture.program);
            gl.drawArrays(gl.TRIANGLES, 0, 3);
        }
        if (this.hasSubtitle) {
            gl.useProgram(this.overlay.program);
            gl.enable(gl.BLEND);
            // Premultiplied, as the canvas is: over a native picture, alpha is the subtitle's.
            gl.blendFuncSeparate(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
            gl.drawArrays(gl.TRIANGLES, 0, 3);
            gl.disable(gl.BLEND);
        }
    }

    // Draws the last picture uploaded over the whole canvas.
    draw() {
        if (this.lost) return;
        this.render(this.canvas.width, this.canvas.height);
    }

    // The picture (with its subtitle) at `width` × `height`, RGBA rows bottom first, into `out`
    // (a Uint8Array of at least width × height × 4). A native picture isn't in it: only its
    // subtitle, premultiplied, on transparent.
    readback(width, height, out) {
        if (this.lost) throw new Error('the GPU is lost');
        const gl = this.gl;
        const size = `${width}x${height}`;
        if (size !== this.targetSize) {
            if (this.target) gl.deleteTexture(this.target);
            if (this.framebuffer) gl.deleteFramebuffer(this.framebuffer);
            this.target = gl.createTexture();
            gl.activeTexture(gl.TEXTURE4);
            gl.bindTexture(gl.TEXTURE_2D, this.target);
            gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, width, height);
            this.framebuffer = gl.createFramebuffer();
            gl.bindFramebuffer(gl.FRAMEBUFFER, this.framebuffer);
            gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, this.target, 0);
            this.targetSize = size;
        }
        gl.bindFramebuffer(gl.FRAMEBUFFER, this.framebuffer);
        this.render(width, height);
        gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, out);
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    }

    clear() {
        this.hasPicture = false;
        this.native = false;
        this.hasSubtitle = false;
        this.draw();
    }

    // The tests' way to lose the GPU on purpose, and get it back.
    lose() {
        const ext = this.gl.getExtension('WEBGL_lose_context');
        if (ext) ext.loseContext();
        return ext;
    }
}
