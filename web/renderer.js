// Draws C++'s YUV pictures with WebGL2: each plane is a texture, and the shader turns YUV into
// RGB with the picture's own matrix (BT.601, 709 or 2020) and range (limited or full).
//
// A picture's slot holds its planes one after another, rows without padding:
//   planes 3: Y (w × h), U (cw × ch), V (cw × ch)
//   planes 2: Y (w × h), UV interleaved (cw × ch, two samples each)  (NV12, P010)
// bps 1: 8-bit samples; bps 2: 16-bit, sampled through EXT_texture_norm16.

const VERTEX = `#version 300 es
out vec2 vUv;
void main() {
    vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));
    vUv = vec2(p.x * 0.5, 1.0 - p.y * 0.5);  // row 0 of the picture is its top
    gl_Position = vec4(p - 1.0, 0.0, 1.0);
}`;

const FRAGMENT = `#version 300 es
precision highp float;
uniform sampler2D uY;
uniform sampler2D uU;
uniform sampler2D uV;
uniform bool uSemiPlanar;
uniform float uScale;
uniform vec3 uOffset;
uniform mat3 uMatrix;
in vec2 vUv;
out vec4 color;
void main() {
    float y = texture(uY, vUv).r;
    vec2 c = uSemiPlanar ? texture(uU, vUv).rg : vec2(texture(uU, vUv).r, texture(uV, vUv).r);
    vec3 yuv = vec3(y, c) * uScale - uOffset;
    color = vec4(clamp(uMatrix * yuv, 0.0, 1.0), 1.0);
}`;

const COEFFICIENTS = { 601: [0.299, 0.114], 709: [0.2126, 0.0722], 2020: [0.2627, 0.0593] };

// The column-major matrix and offset that take sampled YUV (0..1 of `depth` bits) to RGB.
function yuvToRgb(matrix, fullRange, depth) {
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
            y, y, y,                                          // from Y
            0, (-2 * kb * (1 - kb)) / kg * c, 2 * (1 - kb) * c,  // from U (Cb)
            2 * (1 - kr) * c, (-2 * kr * (1 - kr)) / kg * c, 0,  // from V (Cr)
        ]),
        offset: new Float32Array([yOffset, cOffset, cOffset]),
    };
}

export class Renderer {
    constructor(canvas) {
        this.canvas = canvas;
        const gl = canvas.getContext('webgl2', {
            alpha: false, antialias: false, depth: false, stencil: false,
            premultipliedAlpha: false, powerPreference: 'high-performance',
        });
        if (!gl) throw new Error('WebGL2 is not available');
        this.gl = gl;
        this.norm16 = gl.getExtension('EXT_texture_norm16');

        const compile = (type, source) => {
            const shader = gl.createShader(type);
            gl.shaderSource(shader, source);
            gl.compileShader(shader);
            if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(shader));
            return shader;
        };
        const program = gl.createProgram();
        gl.attachShader(program, compile(gl.VERTEX_SHADER, VERTEX));
        gl.attachShader(program, compile(gl.FRAGMENT_SHADER, FRAGMENT));
        gl.linkProgram(program);
        if (!gl.getProgramParameter(program, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(program));
        gl.useProgram(program);
        this.uniforms = {};
        for (const name of ['uY', 'uU', 'uV', 'uSemiPlanar', 'uScale', 'uOffset', 'uMatrix']) {
            this.uniforms[name] = gl.getUniformLocation(program, name);
        }
        gl.uniform1i(this.uniforms.uY, 0);
        gl.uniform1i(this.uniforms.uU, 1);
        gl.uniform1i(this.uniforms.uV, 2);
        gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
        gl.bindVertexArray(gl.createVertexArray());

        this.textures = [];
        this.planes = [];      // {width, height, components, format, type, bytes}
        this.layoutKey = '';
        this.colorKey = '';
        this.hasPicture = false;
    }

    // Makes textures for a new picture layout (size, planes, sample size).
    allocate(meta) {
        const gl = this.gl;
        for (const texture of this.textures) gl.deleteTexture(texture);
        const sixteen = meta.bps === 2;
        const plane = (width, height, components) => ({
            width, height, components,
            internal: sixteen ? (components === 1 ? this.norm16.R16_EXT : this.norm16.RG16_EXT)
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
        gl.uniform1i(this.uniforms.uSemiPlanar, meta.planes === 2 ? 1 : 0);
    }

    // Copies a picture into the textures. The slot can be handed back as soon as this returns.
    upload(bytes, meta) {
        const gl = this.gl;
        if (meta.bps === 2 && !this.norm16) throw new Error('16-bit picture without EXT_texture_norm16');
        const layoutKey = `${meta.w}x${meta.h}:${meta.cw}x${meta.ch}:${meta.planes}:${meta.bps}`;
        if (layoutKey !== this.layoutKey) {
            this.allocate(meta);
            this.layoutKey = layoutKey;
        }
        const colorKey = `${meta.matrix}:${meta.full}:${meta.depth}:${meta.scale}`;
        if (colorKey !== this.colorKey) {
            const { matrix, offset } = yuvToRgb(meta.matrix, meta.full, meta.depth);
            gl.uniformMatrix3fv(this.uniforms.uMatrix, false, matrix);
            gl.uniform3fv(this.uniforms.uOffset, offset);
            gl.uniform1f(this.uniforms.uScale, meta.scale);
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
    }

    // Draws the last picture uploaded over the whole canvas.
    draw() {
        const gl = this.gl;
        gl.viewport(0, 0, this.canvas.width, this.canvas.height);
        if (!this.hasPicture) {
            gl.clearColor(0, 0, 0, 1);
            gl.clear(gl.COLOR_BUFFER_BIT);
            return;
        }
        gl.drawArrays(gl.TRIANGLES, 0, 3);
    }

    clear() {
        this.hasPicture = false;
        this.draw();
    }
}
