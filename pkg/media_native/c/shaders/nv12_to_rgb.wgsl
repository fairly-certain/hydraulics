struct YuvParams {
    // x = y_off, y = cy, z = crv, w = cgu
    c0: vec4<f32>,
    // x = cgv, y = cbu, z = uv_scale_x, w = uv_scale_y
    c1: vec4<f32>,
    // D4 orientation inverse 2x2 matrix: x = m00, y = m01, z = m10, w = m11
    c2: vec4<f32>,
    // D4 orientation inverse offset: x = ox, y = oy, z = 0.0, w = 0.0
    c3: vec4<f32>,
}

var<immediate> params: YuvParams;

@group(0) @binding(0) var y_tex: texture_2d<f32>;
@group(0) @binding(1) var uv_tex: texture_2d<f32>;
@group(0) @binding(2) var samp: sampler;

struct VsOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
}

@vertex
fn vs_main(@builtin(vertex_index) idx: u32) -> VsOut {
    var out: VsOut;
    let x = f32((idx << 1u) & 2u);
    let y = f32(idx & 2u);
    let rot_u = x * params.c2.x + y * params.c2.y + params.c3.x;
    let rot_v = x * params.c2.z + y * params.c2.w + params.c3.y;
    out.uv = vec2<f32>(rot_u * params.c1.z, rot_v * params.c1.w);
    out.pos = vec4<f32>(x * 2.0 - 1.0, y * 2.0 - 1.0, 0.0, 1.0);
    return out;
}

@fragment
fn fs_main(@location(0) uv: vec2<f32>) -> @location(0) vec4<f32> {
    let y = textureSample(y_tex, samp, uv).r * 255.0;
    let uv_sample = textureSample(uv_tex, samp, uv).rg;
    let u = uv_sample.x * 255.0 - 128.0;
    let v = uv_sample.y * 255.0 - 128.0;
    let yy = (y - params.c0.x) * params.c0.y;
    let inv = 1.0 / (256.0 * 255.0);
    let r = clamp((yy + params.c0.z * v) * inv, 0.0, 1.0);
    let g = clamp((yy - params.c0.w * u - params.c1.x * v) * inv, 0.0, 1.0);
    let b = clamp((yy + params.c1.y * u) * inv, 0.0, 1.0);
    return vec4<f32>(r, g, b, 1.0);
}
