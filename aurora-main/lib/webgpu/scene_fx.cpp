#include "scene_fx.hpp"

#include "gpu.hpp"
#include "gpu_prof.hpp"
#include "../internal.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

static std::atomic<bool> s_ao{false}, s_lights{false}, s_volumetrics{false};
// Set when the pipelines cannot be built: the GX thread must then stop recording geometry for effects that will never draw.
static std::atomic<bool> s_unavailable{false};
extern "C" void aurora_set_rt_ambient_occlusion(bool enabled) { s_ao.store(enabled); }
extern "C" void aurora_set_dynamic_lights(bool enabled) { s_lights.store(enabled); }
extern "C" void aurora_set_volumetric_lighting(bool enabled) { s_volumetrics.store(enabled); }

namespace aurora::webgpu::scene_fx {
namespace {
Module Log("aurora::scene_fx");

constexpr uint32_t FroxelSize = 16;  // screen pixels per froxel (render resolution)
constexpr uint32_t FroxelSlices = 64;

// Uniform layout shared by every pass (WGSL struct U below).
struct alignas(16) GpuLight {
  float position[3];
  float radius;
  float color[3];
  float intensity;
};
struct alignas(16) Uniforms {
  float size[4];       // full w, h, half w, half h
  float projection[4]; // GX projection terms (see gpu.cpp eye_depth/eye_position)
  float center[4];     // screen center xy, authored fog present, split-screen QA
  float sunDir[4];     // view space towards light, w unused (0)
  float sunColor[4];   // rgb, w = AO strength (0 = off)
  float fogColor[4];   // rgb, w = volumetric strength (0 = off)
  float fogParams[4];  // near, far, density, height falloff
  float up[4];         // world up in view space, w = light count
  float froxels[4];    // froxel grid x, y, slices, pixels per froxel
  float viewport[4];   // 3D viewport in render pixels: x0, y0, x1, y1
  GpuLight lights[MaxLights];
};
static_assert(sizeof(Uniforms) % 16 == 0);

constexpr std::string_view kCommon = R"(
struct Light { pos_radius: vec4f, color: vec4f };
struct U {
    size: vec4f,
    projection: vec4f,
    center: vec4f,
    sun_dir: vec4f,
    sun_color: vec4f,
    fog_color: vec4f,
    fog_params: vec4f,
    up: vec4f,
    froxels: vec4f,
    viewport: vec4f,
    lights: array<Light, 64>,
};
struct Node { low: vec3f, escape: u32, high: vec3f, leaf: u32 };
struct Tri { a: vec3f, red: f32, b: vec3f, green: f32, c: vec3f, blue: f32 };

fn eye_depth_raw(raw: f32) -> f32 {
    return -u.projection.w / max(raw - u.projection.z, 1e-7);
}
fn eye_from(pixel: vec2f, dim: vec2f, z: f32) -> vec3f {
    let ndc = pixel/dim*2.0-1.0-u.center.xy;
    return z * vec3f(ndc.x/u.projection.x, -ndc.y/u.projection.y, -1.0);
}
fn hash2(p: vec2f) -> f32 {
    // Interleaved gradient noise: stable, well distributed for spatial filtering.
    return fract(52.9829189*fract(dot(p, vec2f(0.06711056, 0.00583715))));
}
fn tri_hit(o: vec3f, d: vec3f, t: Tri) -> f32 {
    let ab = t.b-t.a;
    let ac = t.c-t.a;
    let p = cross(d,ac);
    let det = dot(ab,p);
    if (abs(det)<1e-9) { return -1.0; }
    let inv_det = 1.0/det;
    let fa = o-t.a;
    let uu = dot(fa,p)*inv_det;
    if (uu<0.0 || uu>1.0) { return -1.0; }
    let q = cross(fa,ab);
    let vv = dot(d,q)*inv_det;
    if (vv<0.0 || uu+vv>1.0) { return -1.0; }
    return dot(ac,q)*inv_det;
}
// Closest hit distance along d (unit) within reach, or reach when nothing is hit.
// skip_objects ignores actor/prop triangles (negative red), leaving only scenery.
fn trace(o: vec3f, d: vec3f, reach: f32, any_hit: bool, skip_objects: bool) -> f32 {
    let inv = 1.0/select(d,vec3f(1e-7),abs(d)<vec3f(1e-7));
    let neg_o_inv = -o*inv;
    var best = reach;
    var id = 0u;
    let end = bvh[0].escape;
    for (var visited=0u; id<end && visited<160u; visited++) {
        let n = bvh[id];
        let lo = n.low*inv + neg_o_inv;
        let hi = n.high*inv + neg_o_inv;
        let a = min(lo,hi);
        let b = max(lo,hi);
        if (max(0.0,max(a.x,max(a.y,a.z))) > min(best,min(b.x,min(b.y,b.z)))) {
            id = n.escape;
        } else {
            for (var j=0u; j<(n.leaf & 7u); j++) {
                let tri = tris[(n.leaf >> 3u)+j];
                if (skip_objects && tri.red < 0.0) { continue; }
                let t = tri_hit(o,d,tri);
                if (t > 0.0 && t < best) {
                    best = t;
                    if (any_hit) { return best; }
                }
            }
            id += 1u;
        }
    }
    return best;
}
// Any-hit ray: objects (actors, props; negative red) hit at any distance, scenery only within `contact`.
fn trace_shadow(o: vec3f, d: vec3f, reach: f32, contact: f32) -> bool {
    let inv = 1.0/select(d,vec3f(1e-7),abs(d)<vec3f(1e-7));
    let neg_o_inv = -o*inv;
    var id = 0u;
    let end = bvh[0].escape;
    for (var visited=0u; id<end && visited<160u; visited++) {
        let n = bvh[id];
        let lo = n.low*inv + neg_o_inv;
        let hi = n.high*inv + neg_o_inv;
        let a = min(lo,hi);
        let b = max(lo,hi);
        if (max(0.0,max(a.x,max(a.y,a.z))) > min(reach,min(b.x,min(b.y,b.z)))) {
            id = n.escape;
        } else {
            for (var j=0u; j<(n.leaf & 7u); j++) {
                let tri = tris[(n.leaf >> 3u)+j];
                let t = tri_hit(o,d,tri);
                if (t > 0.0 && t < select(contact, reach, tri.red < 0.0)) { return true; }
            }
            id += 1u;
        }
    }
    return false;
}
fn light_falloff(d2: f32, r: f32) -> f32 {
    // Windowed inverse square: smooth zero at the radius, no singularity at the source.
    let x = d2/(r*r);
    let w = clamp(1.0-x*x, 0.0, 1.0);
    return w*w/(1.0+16.0*x);
}
)";

constexpr std::string_view kRender = R"(
@group(0) @binding(0) var<uniform> u: U;
@group(0) @binding(1) var lin: sampler;
@group(0) @binding(2) var scene: texture_2d<f32>;
@group(0) @binding(3) var depth: texture_2d<f32>;
@group(0) @binding(4) var aux: texture_2d<f32>;
@group(0) @binding(5) var<storage, read> bvh: array<Node>;
@group(0) @binding(6) var<storage, read> tris: array<Tri>;
@group(0) @binding(7) var volume: texture_3d<f32>;

@vertex fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    var q = array<vec2f,3>(vec2f(-1,1), vec2f(-1,-3), vec2f(3,1));
    return vec4f(q[i], 0, 1);
}
fn full_dim() -> vec2i { return vec2i(textureDimensions(depth)); }
fn load_eye(p: vec2i) -> vec3f {
    let dim = full_dim();
    let q = clamp(p, vec2i(0), dim-1);
    return eye_from(vec2f(q)+0.5, vec2f(dim), eye_depth_raw(textureLoad(depth,q,0).r));
}
fn depth_normal(p: vec2i, c: vec3f) -> vec3f {
    let l = c-load_eye(p-vec2i(1,0));
    let r = load_eye(p+vec2i(1,0))-c;
    let t = c-load_eye(p-vec2i(0,1));
    let b = load_eye(p+vec2i(0,1))-c;
    let n = cross(select(b,t,abs(t.z)<abs(b.z)), select(r,l,abs(l.z)<abs(r.z)));
    return n*inverseSqrt(max(dot(n,n),1e-20));
}

// Half resolution: r = 1 (unused), g = ambient visibility, b = 0 (unused), a = coverage.
@fragment fn fs_trace(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let hp = vec2i(pos.xy);
    let dim = full_dim();
    // Fixed sample positions and noise: without temporal accumulation a per-frame pattern would shimmer.
    let p = min(hp*2, dim-1);
    let raw = textureLoad(depth,p,0).r;
    if (raw <= 1e-7) { return vec4f(1,1,0,0); }
    let c = load_eye(p);
    let n = depth_normal(p,c);
    let z = -c.z;
    // 4x4 interleaved sampling: each pixel of a 4x4 block takes a different one of 16 stratified samples
    // (Bayer order), and the filter (box4 x box4) averages exactly one full set, so no noise pattern
    // survives on smooth surfaces. Interleaved gradient noise left diagonal stripes through the blur.
    let cx = vec2u(hp) & vec2u(3u);
    let b0 = ((cx.x & 1u)*2u) ^ ((cx.y & 1u)*3u);
    let b1 = ((cx.x >> 1u)*2u) ^ ((cx.y >> 1u)*3u);
    let si = f32(b0*4u + b1);
    let sa = si*2.39996323;
    let su = (si+0.5)/16.0;
    let tangent = normalize(cross(select(vec3f(0,1,0),vec3f(1,0,0),abs(n.y)>0.9),n));
    let bitangent = cross(n,tangent);
    let origin = c + n*max(0.012, z*0.0015);
    // Actors and props (object triangles) keep their authored shading: their low-poly shells, hair cards and
    // each other would otherwise print hard blotches on skin and cloth. Scenery still grounds them through
    // ambient occlusion. A short primary-ray probe finds the tag.
    let view = normalize(c);
    let probe = max(0.05, z*0.004);
    let actor = trace_shadow(c - view*probe, view, 2.0*probe, 0.0);
    var ambient = 1.0;
    if (u.sun_color.w > 0.0) {
        // One cosine-weighted ray; neighbours use rotated directions and the filter averages them.
        let a = sa + 1.0;
        let r2 = su*0.85+0.1;
        let r = sqrt(r2);
        let d = normalize(tangent*cos(a)*r + bitangent*sin(a)*r + n*sqrt(1.0-r2));
        let reach = clamp(z*0.06, 0.25, 60.0);
        let t = trace(origin, d, reach, false, actor);
        ambient = smoothstep(0.0, 1.0, t/reach);
    }
    return vec4f(1.0, ambient, 0.0, 1.0);
}

// Separable depth-aware 7-tap tent (H + V = 4x4 box convolved with itself, 14 taps vs 49):
// nulls the 4x4 interleaved sample pattern while cutting texture bandwidth 3.5x.
fn filter_axis(hp: vec2i, step: vec2i) -> vec4f {
    let hdim = vec2i(textureDimensions(aux));
    let dim = full_dim();
    let centre = textureLoad(aux,hp,0);
    if (centre.a <= 0.0) { return centre; }
    let z = eye_depth_raw(textureLoad(depth,min(hp*2,dim-1),0).r);
    let inv_z = 1.0/max(z,1e-4);
    var sum = vec3f(0);
    var total = 0.0;
    for (var k=-3; k<=3; k++) {
        let q = clamp(hp+step*k, vec2i(0), hdim-1);
        let tap = textureLoad(aux,q,0);
        if (tap.a <= 0.0) { continue; }
        let zq = eye_depth_raw(textureLoad(depth,min(q*2,dim-1),0).r);
        let e = (zq-z)*inv_z;
        let w = f32(4-abs(k)) / (1.0+2500.0*e*e);
        sum += w*tap.rgb;
        total += w;
    }
    return vec4f(sum/max(total,1e-5), 1.0);
}
@fragment fn fs_filter_h(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    return filter_axis(vec2i(pos.xy), vec2i(1,0));
}
@fragment fn fs_filter_v(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    return filter_axis(vec2i(pos.xy), vec2i(0,1));
}

fn slice_of(z: f32) -> f32 {
    let near = u.fog_params.x;
    let far = u.fog_params.y;
    return clamp(log(max(z,near)/near)/log(far/near), 0.0, 1.0);
}

@fragment fn fs_composite(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let p = vec2i(pos.xy);
    let dim = full_dim();
    var base = textureLoad(scene,p,0);
    if (u.center.w > 0.5 && f32(p.x) < 0.5*f32(dim.x)) { return base; }
    let pf = vec2f(p)+0.5;
    if (any(pf < u.viewport.xy) || any(pf > u.viewport.zw)) { return base; }
    let raw = textureLoad(depth,p,0).r;
    let sky = raw <= 1e-7;
    var lit = base.rgb;
    var z = 1e9;
    if (!sky) {
        let c = load_eye(p);
        z = -c.z;
        let n = depth_normal(p,c);
        if (u.sun_color.w > 0.0) {
            // Joint bilateral upsample of the filtered trace.
            let hdim = vec2i(textureDimensions(aux));
            let g = vec2f(p)*0.5 - 0.25;
            let base_cell = vec2i(floor(g));
            var acc = vec3f(0);
            var total = 0.0;
            for (var y=0; y<=1; y++) { for (var x=0; x<=1; x++) {
                let q = clamp(base_cell+vec2i(x,y), vec2i(0), hdim-1);
                let tap = textureLoad(aux,q,0);
                let zq = eye_depth_raw(textureLoad(depth,min(q*2,dim-1),0).r);
                let f = 1.0-abs(g-vec2f(base_cell+vec2i(x,y)));
                let e = abs(zq-z)/max(z,1e-4);
                let w = max(f.x*f.y,1e-3)*tap.a/(1.0+4000.0*e*e);
                acc += w*tap.rgb;
                total += w;
            }}
            let t = select(vec3f(1,1,0), acc/total, total > 1e-4);
            let occlusion = (1.0-t.g) * u.sun_color.w;
            lit = lit * (1.0 - 0.55*occlusion);
        }
        let count = u32(u.up.w);
        if (count > 0u) {
            var light = vec3f(0);
            for (var i=0u; i<count; i++) {
                let L = u.lights[i];
                let d = L.pos_radius.xyz - c;
                let d2 = dot(d,d);
                let r = L.pos_radius.w;
                if (d2 >= r*r) { continue; }
                let ndl = max(dot(n, d*inverseSqrt(max(d2,1e-8))), 0.0);
                light += L.color.rgb * L.color.w * light_falloff(d2, r) * (0.25 + 0.75*ndl);
            }
            // Compressed so overlapping glows saturate gracefully; mostly modulates the surface colour, with a
            // small additive term so dark materials still catch the light.
            let l = light / (1.0 + 0.6*max(light.r, max(light.g, light.b)));
            lit += l * (0.9*base.rgb + 0.05);
        }
    }
    if (u.fog_color.w > 0.0) {
        let uv = (vec2f(p)+0.5)/vec2f(dim);
        let s = select(slice_of(z), 1.0, sky);
        let v = textureSampleLevel(volume, lin, vec3f(uv, s), 0.0);
        lit = lit*v.a + v.rgb;
    }
    // Hue-preserving shoulder.
    lit /= max(1.0, max(lit.r, max(lit.g, lit.b)));
    return vec4f(lit, base.a);
}
)";

constexpr std::string_view kCompute = R"(
@group(0) @binding(0) var<uniform> u: U;
@group(0) @binding(5) var<storage, read> bvh: array<Node>;
@group(0) @binding(6) var<storage, read> tris: array<Tri>;
@group(0) @binding(9) var src: texture_3d<f32>;
@group(0) @binding(10) var dst: texture_storage_3d<rgba16float, write>;

fn slice_depth(s: f32) -> f32 {
    let near = u.fog_params.x;
    let far = u.fog_params.y;
    return near*pow(far/near, s/u.froxels.z);
}
fn phase_hg(c: f32, g: f32) -> f32 {
    let g2 = g*g;
    return (1.0-g2)/(12.5663706*pow(max(1.0+g2-2.0*g*c,1e-4),1.5));
}

// Per froxel: rgb = in-scattered radiance density, a = extinction.
@compute @workgroup_size(8,8,1) fn cs_inject(@builtin(global_invocation_id) id: vec3u) {
    let grid = vec3u(u.froxels.xyz);
    if (any(id >= grid)) { return; }
    let pixel = (vec2f(id.xy)+0.5)*u.froxels.w;
    let z = slice_depth(f32(id.z)+0.5);
    let p = eye_from(pixel, u.size.xy, z);
    let view = normalize(p);
    let height = dot(p, u.up.xyz);
    let density = u.fog_params.z * exp(-max(height,0.0)*u.fog_params.w);
    if (density < 1e-7) {
        textureStore(dst, id, vec4f(0.0));
        return;
    }
    // Ambient in-scatter equals the authored fog colour, so haze converges to the game's own fog instead
    // of darkening; sun shafts and glow halos are added on top.
    // Only where the game authored fog (center.z): an unfogged scene gets shafts and halos, not invented haze.
    var light = u.fog_color.rgb * 0.4 * u.center.z;
    if (u.sun_color.x+u.sun_color.y+u.sun_color.z > 0.0) {
        // sun_dir is already normalized on CPU.
        let l = u.sun_dir.xyz;
        let reach = clamp(z*6.0, 300.0, 8000.0);
        let visible = select(1.0, 0.0, trace(p, l, reach, true, false) < reach);
        light += u.sun_color.rgb * visible * phase_hg(dot(-view,l), 0.6) * 2.2;
    }
    let count = u32(u.up.w);
    for (var i=0u; i<count; i++) {
        let L = u.lights[i];
        let d = L.pos_radius.xyz - p;
        let d2 = dot(d,d);
        let r = L.pos_radius.w*1.4;
        if (d2 >= r*r) { continue; }
        light += L.color.rgb * L.color.w * light_falloff(d2, r) * 3.0;
    }
    textureStore(dst, id, vec4f(light*density, density));
}

// Front-to-back integration along each froxel column: rgb = in-scatter so far, a = transmittance.
@compute @workgroup_size(8,8,1) fn cs_integrate(@builtin(global_invocation_id) id: vec3u) {
    let grid = vec3u(u.froxels.xyz);
    if (any(id.xy >= grid.xy)) { return; }
    var scatter = vec3f(0);
    var transmittance = 1.0;
    var previous = slice_depth(0.0);
    for (var s=0u; s<grid.z; s++) {
        let next = slice_depth(f32(s)+1.0);
        let step = next-previous;
        previous = next;
        let v = textureLoad(src, vec3u(id.xy, s), 0);
        let ext = max(v.a, 1e-7);
        let t = exp(-ext*step);
        scatter += transmittance * v.rgb * (1.0-t)/ext;
        transmittance *= t;
        // Scattering adds atmosphere, never a white-out: compress the accumulated radiance.
        let added = scatter*u.fog_color.w;
        let m = max(added.r, max(added.g, added.b));
        let compressed = added * select(1.0, (0.3 + (m-0.3)/(1.0+2.0*(m-0.3)))/max(m,1e-5), m > 0.3);
        textureStore(dst, vec3u(id.xy, s), vec4f(compressed, mix(1.0, transmittance, u.fog_color.w*u.center.z)));
    }
}
)";

struct Target {
  wgpu::Texture texture;
  wgpu::TextureView view;
  uint32_t width = 0, height = 0, depth = 1;
};

struct RenderGroupEntry {
  WGPUBuffer uniform = nullptr;
  WGPUTextureView scene = nullptr, depth = nullptr, aux = nullptr, volume = nullptr;
  wgpu::BindGroup group;
};
struct ComputeGroupEntry {
  WGPUBuffer uniform = nullptr;
  WGPUTextureView src = nullptr, dst = nullptr;
  wgpu::BindGroup group;
};

struct State {
  bool built = false, failed = false;
  wgpu::BindGroupLayout renderLayout, computeLayout;
  wgpu::RenderPipeline trace, filterH, filterV, composite;
  wgpu::ComputePipeline inject, integrate;
  wgpu::Buffer uniform, replayUniform;
  wgpu::Sampler linear;
  Target traced, filterTemp, filtered, injected, volume, dummyVolume;
  TextureWithSampler output;
  wgpu::Buffer nodes, triangles;
  std::array<RenderGroupEntry, 8> renderGroupCache{};
  uint32_t renderGroupNext = 0;
  std::array<ComputeGroupEntry, 4> computeGroupCache{};
  uint32_t computeGroupNext = 0;
  Uniforms last{};
  bool haveLast = false;
  struct Dump { wgpu::Buffer buffer; uint32_t pitch, w, h; std::string path; };
  std::vector<Dump> pendingDumps;
  uint32_t frame = 0;
};
State g;

Target make_target(uint32_t w, uint32_t h, uint32_t d, wgpu::TextureFormat format, wgpu::TextureUsage usage,
                   const char* label) {
  const wgpu::TextureDescriptor desc{.label = label, .usage = usage,
      .dimension = d > 1 ? wgpu::TextureDimension::e3D : wgpu::TextureDimension::e2D,
      .size = {w, h, d}, .format = format};
  Target t{.texture = g_device.CreateTexture(&desc), .width = w, .height = h, .depth = d};
  t.view = t.texture.CreateView();
  return t;
}

wgpu::ShaderModule module(std::string_view a, std::string_view b, const char* label) {
  const std::string source = std::string(a) + std::string(b);
  wgpu::ShaderSourceWGSL wgsl{};
  wgsl.code = source.c_str();
  const wgpu::ShaderModuleDescriptor desc{.nextInChain = &wgsl, .label = label};
  return g_device.CreateShaderModule(&desc);
}

bool build() {
  if (g.built || g.failed) return g.built;
  using S = wgpu::ShaderStage;
  const auto tex = [](uint32_t b, wgpu::TextureSampleType type, wgpu::TextureViewDimension dim, S vis) {
    return wgpu::BindGroupLayoutEntry{.binding = b, .visibility = vis, .texture = {.sampleType = type, .viewDimension = dim}};
  };
  const auto storage = [](uint32_t b, S vis) {
    return wgpu::BindGroupLayoutEntry{.binding = b, .visibility = vis, .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}};
  };
  const std::array renderEntries{
      wgpu::BindGroupLayoutEntry{.binding = 0, .visibility = S::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform}},
      wgpu::BindGroupLayoutEntry{.binding = 1, .visibility = S::Fragment, .sampler = {.type = wgpu::SamplerBindingType::Filtering}},
      tex(2, wgpu::TextureSampleType::Float, wgpu::TextureViewDimension::e2D, S::Fragment),
      tex(3, wgpu::TextureSampleType::UnfilterableFloat, wgpu::TextureViewDimension::e2D, S::Fragment),
      tex(4, wgpu::TextureSampleType::Float, wgpu::TextureViewDimension::e2D, S::Fragment),
      storage(5, S::Fragment), storage(6, S::Fragment),
      tex(7, wgpu::TextureSampleType::Float, wgpu::TextureViewDimension::e3D, S::Fragment),
  };
  const wgpu::BindGroupLayoutDescriptor renderDesc{.entryCount = renderEntries.size(), .entries = renderEntries.data()};
  g.renderLayout = g_device.CreateBindGroupLayout(&renderDesc);
  const std::array computeEntries{
      wgpu::BindGroupLayoutEntry{.binding = 0, .visibility = S::Compute, .buffer = {.type = wgpu::BufferBindingType::Uniform}},
      storage(5, S::Compute), storage(6, S::Compute),
      tex(9, wgpu::TextureSampleType::UnfilterableFloat, wgpu::TextureViewDimension::e3D, S::Compute),
      wgpu::BindGroupLayoutEntry{.binding = 10, .visibility = S::Compute,
          .storageTexture = {.access = wgpu::StorageTextureAccess::WriteOnly, .format = wgpu::TextureFormat::RGBA16Float,
                             .viewDimension = wgpu::TextureViewDimension::e3D}},
  };
  const wgpu::BindGroupLayoutDescriptor computeDesc{.entryCount = computeEntries.size(), .entries = computeEntries.data()};
  g.computeLayout = g_device.CreateBindGroupLayout(&computeDesc);

  const auto renderModule = module(kCommon, kRender, "Scene FX render");
  const auto computeModule = module(kCommon, kCompute, "Scene FX volume");
  const wgpu::PipelineLayoutDescriptor rl{.bindGroupLayoutCount = 1, .bindGroupLayouts = &g.renderLayout};
  const auto renderPipelineLayout = g_device.CreatePipelineLayout(&rl);
  const auto make = [&](const char* entry, wgpu::TextureFormat format, const char* label) {
    const wgpu::ColorTargetState target{.format = format};
    const wgpu::FragmentState fragment{.module = renderModule, .entryPoint = entry, .targetCount = 1, .targets = &target};
    const wgpu::RenderPipelineDescriptor desc{.label = label, .layout = renderPipelineLayout,
        .vertex = {.module = renderModule, .entryPoint = "vs_main"}, .fragment = &fragment};
    return g_device.CreateRenderPipeline(&desc);
  };
  g.trace = make("fs_trace", wgpu::TextureFormat::RGBA8Unorm, "Scene FX trace");
  g.filterH = make("fs_filter_h", wgpu::TextureFormat::RGBA8Unorm, "Scene FX filter H");
  g.filterV = make("fs_filter_v", wgpu::TextureFormat::RGBA8Unorm, "Scene FX filter V");
  g.composite = make("fs_composite", g_graphicsConfig.surfaceConfiguration.format, "Scene FX composite");
  const wgpu::PipelineLayoutDescriptor cl{.bindGroupLayoutCount = 1, .bindGroupLayouts = &g.computeLayout};
  const auto computePipelineLayout = g_device.CreatePipelineLayout(&cl);
  const auto makeCompute = [&](const char* entry, const char* label) {
    const wgpu::ComputePipelineDescriptor desc{.label = label, .layout = computePipelineLayout,
        .compute = {.module = computeModule, .entryPoint = entry}};
    return g_device.CreateComputePipeline(&desc);
  };
  g.inject = makeCompute("cs_inject", "Scene FX froxel inject");
  g.integrate = makeCompute("cs_integrate", "Scene FX froxel integrate");
  const wgpu::BufferDescriptor ub{.label = "Scene FX uniforms",
      .usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform, .size = sizeof(Uniforms)};
  g.uniform = g_device.CreateBuffer(&ub);
  g.replayUniform = g_device.CreateBuffer(&ub);
  const wgpu::SamplerDescriptor sd{.addressModeU = wgpu::AddressMode::ClampToEdge,
      .addressModeV = wgpu::AddressMode::ClampToEdge, .addressModeW = wgpu::AddressMode::ClampToEdge,
      .magFilter = wgpu::FilterMode::Linear, .minFilter = wgpu::FilterMode::Linear};
  g.linear = g_device.CreateSampler(&sd);
  const auto storageUsage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
  const wgpu::BufferDescriptor nb{.label = "Scene FX BVH nodes", .usage = storageUsage,
      .size = sizeof(rtgi::Node) * rtgi::TriangleLimit};
  const wgpu::BufferDescriptor tb{.label = "Scene FX BVH triangles", .usage = storageUsage,
      .size = sizeof(rtgi::Triangle) * rtgi::TriangleLimit};
  g.nodes = g_device.CreateBuffer(&nb);
  g.triangles = g_device.CreateBuffer(&tb);
  g.dummyVolume = make_target(1, 1, 2, wgpu::TextureFormat::RGBA16Float,
                              wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::StorageBinding, "Scene FX empty volume");
  g.failed = !g.trace || !g.filterH || !g.filterV || !g.composite || !g.inject || !g.integrate;
  g.built = !g.failed;
  if (g.failed) {
    s_unavailable.store(true, std::memory_order_relaxed);
    Log.error("Scene FX pipelines failed to build; effects disabled");
  }
  return g.built;
}

void ensure(Target& t, uint32_t w, uint32_t h, uint32_t d, wgpu::TextureFormat format, wgpu::TextureUsage usage,
            const char* label) {
  if (!t.texture || t.width != w || t.height != h || t.depth != d) {
    t = make_target(w, h, d, format, usage, label);
    g.renderGroupCache = {};
    g.computeGroupCache = {};
  }
}

void fullscreen(const wgpu::CommandEncoder& encoder, const wgpu::RenderPipeline& pipeline, const wgpu::TextureView& out,
                const wgpu::BindGroup& group, const char* label) {
  const wgpu::RenderPassColorAttachment attachment{.view = out, .loadOp = wgpu::LoadOp::Clear,
                                                   .storeOp = wgpu::StoreOp::Store};
  const wgpu::RenderPassDescriptor desc{.label = label, .colorAttachmentCount = 1, .colorAttachments = &attachment,
                                        .timestampWrites = gpu_prof::pass_writes(label)};
  auto pass = encoder.BeginRenderPass(&desc);
  pass.SetPipeline(pipeline);
  pass.SetBindGroup(0, group);
  pass.Draw(3);
  pass.End();
}
} // namespace

static bool available() noexcept { return !s_unavailable.load(std::memory_order_relaxed); }
bool ambient_occlusion_enabled() noexcept { return s_ao.load(std::memory_order_relaxed) && available(); }
bool lights_enabled() noexcept { return s_lights.load(std::memory_order_relaxed) && available(); }
bool volumetrics_enabled() noexcept { return s_volumetrics.load(std::memory_order_relaxed) && available(); }
bool needs_geometry() noexcept { return ambient_occlusion_enabled() || volumetrics_enabled(); }
bool any_enabled() noexcept { return needs_geometry() || lights_enabled(); }

const TextureWithSampler& apply(const wgpu::CommandEncoder& encoder, const TextureWithSampler& lit,
                                const wgpu::TextureView& depth, std::array<float, 4> projection,
                                std::array<float, 2> screenCenter, std::span<const rtgi::Triangle> triangles,
                                std::span<const rtgi::Node> nodes, const Frame& frame, bool replay) {
  if (!any_enabled() || !depth || !lit.view || !build()) return lit;
  if (!replay && !g.pendingDumps.empty()) {
    // Copies recorded last frame have been submitted by now.
    for (auto& d : g.pendingDumps) {
      d.buffer.MapAsync(wgpu::MapMode::Read, 0, uint64_t(d.pitch) * d.h, wgpu::CallbackMode::AllowProcessEvents,
          [d](wgpu::MapAsyncStatus status, wgpu::StringView) {
            if (status != wgpu::MapAsyncStatus::Success) return;
            if (auto* file = std::fopen(d.path.c_str(), "wb")) {
              const auto* bytes = static_cast<const uint8_t*>(d.buffer.GetConstMappedRange());
              for (uint32_t y = 0; y < d.h; ++y) std::fwrite(bytes + size_t(y) * d.pitch, 4, d.w, file);
              std::fclose(file);
            }
            d.buffer.Unmap();
          });
    }
    g.pendingDumps.clear();
  }
  if (replay && !g.haveLast) return lit;
  const uint32_t w = lit.size.width, h = lit.size.height;
  const uint32_t hw = (w + 1) / 2, hh = (h + 1) / 2;
  const bool haveBvh = !nodes.empty();
  const bool ao = ambient_occlusion_enabled() && haveBvh;
  const bool volumetric = volumetrics_enabled();

  Uniforms un{};
  if (replay) {
    un = g.last;
  } else {
    un.size[0] = float(w); un.size[1] = float(h); un.size[2] = float(hw); un.size[3] = float(hh);
    std::memcpy(un.projection, projection.data(), sizeof(un.projection));
    un.center[0] = screenCenter[0];
    un.center[1] = screenCenter[1];
    ++g.frame;
    un.center[2] = frame.fogValid ? 1.f : 0.f; // authored fog present: ambient haze and extinction allowed
    static const bool split = [] { const char* v = std::getenv("SIN_SCENEFX_SPLIT"); return v && *v == '1'; }();
    un.center[3] = split ? 1.f : 0.f;
    // Stage light: authored GX directional light when the main pass used one, else a high default.
    std::array<float, 3> sun = frame.sunValid ? frame.sunDirection : std::array<float, 3>{0.25f, 0.85f, 0.35f};
    if (!frame.sunValid && frame.upValid) {
      for (unsigned i = 0; i < 3; ++i) sun[i] = frame.up[i];
      sun[0] += 0.3f; sun[2] += 0.25f;
    }
    const float len = std::max(1e-6f, std::hypot(sun[0], sun[1], sun[2]));
    for (unsigned i = 0; i < 3; ++i) un.sunDir[i] = sun[i] / len;
    un.sunDir[3] = 0.f;
    const auto sunColor = frame.sunValid ? frame.sunColor : std::array<float, 3>{1.f, 0.95f, 0.86f};
    // Shafts need a medium: without authored fog they would only lift the scene's blacks.
    for (unsigned i = 0; i < 3; ++i) un.sunColor[i] = volumetric && frame.fogValid ? sunColor[i] : 0.f;
    un.sunColor[3] = ao ? 1.f : 0.f;
    const auto fogColor = frame.fogValid ? frame.fogColor : std::array<float, 3>{0.55f, 0.6f, 0.68f};
    for (unsigned i = 0; i < 3; ++i) un.fogColor[i] = fogColor[i];
    un.fogColor[3] = volumetric ? 1.f : 0.f;
    // Froxel range follows the authored fog so scattering builds where the game already hazes.
    const float fogEnd = frame.fogValid && frame.fogEnd > frame.fogStart ? frame.fogEnd : 3000.f;
    un.fogParams[0] = 2.f;
    un.fogParams[1] = std::clamp(fogEnd * 1.2f, 200.f, 20000.f);
    un.fogParams[2] = 0.15f / std::max(un.fogParams[1], 1.f);
    un.fogParams[3] = 1.f / std::max(0.12f * un.fogParams[1], 1.f);
    if (frame.upValid) for (unsigned i = 0; i < 3; ++i) un.up[i] = frame.up[i];
    else un.up[1] = 1.f;
    const uint32_t count = lights_enabled() ? std::min(frame.lightCount, MaxLights) : 0u;
    un.up[3] = float(count);
    for (uint32_t i = 0; i < count; ++i) {
      const auto& l = frame.lights[i];
      std::memcpy(un.lights[i].position, l.position.data(), sizeof(float) * 3);
      un.lights[i].radius = l.radius;
      std::memcpy(un.lights[i].color, l.color.data(), sizeof(float) * 3);
      un.lights[i].intensity = l.intensity;
    }
    un.froxels[0] = float((w + FroxelSize - 1) / FroxelSize);
    un.froxels[1] = float((h + FroxelSize - 1) / FroxelSize);
    un.froxels[2] = float(FroxelSlices);
    un.froxels[3] = float(FroxelSize);
    un.viewport[0] = frame.viewport[0];
    un.viewport[1] = frame.viewport[1];
    un.viewport[2] = frame.viewport[2] > 0.f ? frame.viewport[2] : float(w);
    un.viewport[3] = frame.viewport[3] > 0.f ? frame.viewport[3] : float(h);
    g.last = un;
    g.haveLast = true;
  }
  g_queue.WriteBuffer(replay ? g.replayUniform : g.uniform, 0, &un, sizeof(un));
  const auto& uniform = replay ? g.replayUniform : g.uniform;

  wgpu::Buffer nodeBuffer = g.nodes;
  wgpu::Buffer triangleBuffer = g.triangles;
  if (!replay && !nodes.empty()) {
    g_queue.WriteBuffer(g.nodes, 0, nodes.data(), std::min(nodes.size_bytes(), sizeof(rtgi::Node) * rtgi::TriangleLimit));
    g_queue.WriteBuffer(g.triangles, 0, triangles.data(),
                        std::min(triangles.size_bytes(), sizeof(rtgi::Triangle) * rtgi::TriangleLimit));
  }
  if (!haveBvh) {
    // An empty tree: node 0 escapes immediately. Replays never trace, and their queue write would land ahead
    // of the next native frame's still-unsubmitted trace and blank its BVH for a frame.
    static const rtgi::Node empty{.escape = 0, .leaf = 0};
    if (!replay) g_queue.WriteBuffer(g.nodes, 0, &empty, sizeof(empty));
    nodeBuffer = g.nodes;
    triangleBuffer = g.triangles;
  }

  using U = wgpu::TextureUsage;
  ensure(g.traced, hw, hh, 1, wgpu::TextureFormat::RGBA8Unorm, U::RenderAttachment | U::TextureBinding, "Scene FX trace");
  ensure(g.filterTemp, hw, hh, 1, wgpu::TextureFormat::RGBA8Unorm, U::RenderAttachment | U::TextureBinding, "Scene FX filter H");
  ensure(g.filtered, hw, hh, 1, wgpu::TextureFormat::RGBA8Unorm, U::RenderAttachment | U::TextureBinding, "Scene FX filtered");
  const uint32_t fx = uint32_t(un.froxels[0]), fy = uint32_t(un.froxels[1]);
  if (volumetric) {
    ensure(g.injected, fx, fy, FroxelSlices, wgpu::TextureFormat::RGBA16Float, U::StorageBinding | U::TextureBinding,
           "Scene FX froxels");
    ensure(g.volume, fx, fy, FroxelSlices, wgpu::TextureFormat::RGBA16Float, U::StorageBinding | U::TextureBinding,
           "Scene FX volume");
  }
  if (!g.output.texture || g.output.size.width != w || g.output.size.height != h ||
      g.output.format != g_graphicsConfig.surfaceConfiguration.format) {
    g.output = create_render_texture(w, h, false);
    g.output.sampler = lit.sampler;
  }

  const auto renderGroup = [&](const wgpu::TextureView& aux, const wgpu::TextureView& volume) -> const wgpu::BindGroup& {
    for (auto& e : g.renderGroupCache) {
      if (e.group && e.uniform == uniform.Get() && e.scene == lit.view.Get() && e.depth == depth.Get() &&
          e.aux == aux.Get() && e.volume == volume.Get()) {
        return e.group;
      }
    }
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .buffer = uniform, .size = sizeof(Uniforms)},
        wgpu::BindGroupEntry{.binding = 1, .sampler = g.linear},
        wgpu::BindGroupEntry{.binding = 2, .textureView = lit.view},
        wgpu::BindGroupEntry{.binding = 3, .textureView = depth},
        wgpu::BindGroupEntry{.binding = 4, .textureView = aux},
        wgpu::BindGroupEntry{.binding = 5, .buffer = nodeBuffer},
        wgpu::BindGroupEntry{.binding = 6, .buffer = triangleBuffer},
        wgpu::BindGroupEntry{.binding = 7, .textureView = volume},
    };
    const wgpu::BindGroupDescriptor desc{.layout = g.renderLayout, .entryCount = entries.size(), .entries = entries.data()};
    auto& slot = g.renderGroupCache[g.renderGroupNext++ % g.renderGroupCache.size()];
    slot = {uniform.Get(), lit.view.Get(), depth.Get(), aux.Get(), volume.Get(), g_device.CreateBindGroup(&desc)};
    return slot.group;
  };
  const auto computeGroup = [&](const wgpu::TextureView& src, const wgpu::TextureView& dst) -> const wgpu::BindGroup& {
    for (auto& e : g.computeGroupCache) {
      if (e.group && e.uniform == uniform.Get() && e.src == src.Get() && e.dst == dst.Get()) {
        return e.group;
      }
    }
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .buffer = uniform, .size = sizeof(Uniforms)},
        wgpu::BindGroupEntry{.binding = 5, .buffer = nodeBuffer},
        wgpu::BindGroupEntry{.binding = 6, .buffer = triangleBuffer},
        wgpu::BindGroupEntry{.binding = 9, .textureView = src},
        wgpu::BindGroupEntry{.binding = 10, .textureView = dst},
    };
    const wgpu::BindGroupDescriptor desc{.layout = g.computeLayout, .entryCount = entries.size(), .entries = entries.data()};
    auto& slot = g.computeGroupCache[g.computeGroupNext++ % g.computeGroupCache.size()];
    slot = {uniform.Get(), src.Get(), dst.Get(), g_device.CreateBindGroup(&desc)};
    return slot.group;
  };
  const auto& volumeView = volumetric && g.volume.view ? g.volume.view : g.dummyVolume.view;

  if (!replay) {
    if (ao) {
      fullscreen(encoder, g.trace, g.traced.view, renderGroup(g.filtered.view, volumeView), "Scene FX trace");
      fullscreen(encoder, g.filterH, g.filterTemp.view, renderGroup(g.traced.view, volumeView), "Scene FX filter");
      fullscreen(encoder, g.filterV, g.filtered.view, renderGroup(g.filterTemp.view, volumeView), "Scene FX filter");
    }
    if (volumetric) {
      const wgpu::ComputePassDescriptor cd{.label = "Scene FX volume",
                                           .timestampWrites = gpu_prof::pass_writes("Scene FX volume")};
      auto pass = encoder.BeginComputePass(&cd);
      pass.SetPipeline(g.inject);
      pass.SetBindGroup(0, computeGroup(g.dummyVolume.view, g.injected.view));
      pass.DispatchWorkgroups((fx + 7) / 8, (fy + 7) / 8, FroxelSlices);
      pass.SetPipeline(g.integrate);
      pass.SetBindGroup(0, computeGroup(g.injected.view, g.volume.view));
      pass.DispatchWorkgroups((fx + 7) / 8, (fy + 7) / 8, 1);
      pass.End();
    }
  }
  fullscreen(encoder, g.composite, g.output.view, renderGroup(g.filtered.view, volumeView), "Scene FX composite");
  // QA: SIN_SCENEFX_DUMP=<prefix> writes the input and output of every 300th native frame (raw 4-byte texels,
  // surface format) so effects can be compared on the very same frame.
  static const char* dump = std::getenv("SIN_SCENEFX_DUMP");
  // SIN_SCENEFX_DUMP_BURST=<n> dumps n consecutive native frames from there (frame-to-frame flicker checks).
  static const uint32_t burst = [] {
    const char* v = std::getenv("SIN_SCENEFX_DUMP_BURST");
    return v && *v ? std::clamp<uint32_t>(uint32_t(std::atoi(v)), 1u, 60u) : 1u;
  }();
  if (dump && *dump && !replay && g.frame % 300 >= 150 && g.frame % 300 < 150 + burst) {
    const uint32_t pitch = (w * 4 + 255) & ~255u;
    for (auto [texture, tag] : {std::pair{lit.texture, "in"}, std::pair{g.output.texture, "out"}}) {
      if (!(texture.GetUsage() & wgpu::TextureUsage::CopySrc)) continue;
      const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
                                      .size = uint64_t(pitch) * h};
      auto buffer = g_device.CreateBuffer(&bd);
      const wgpu::TexelCopyTextureInfo src{.texture = texture};
      const wgpu::TexelCopyBufferInfo dst{.layout = {.bytesPerRow = pitch}, .buffer = buffer};
      const wgpu::Extent3D extent{w, h, 1};
      encoder.CopyTextureToBuffer(&src, &dst, &extent);
      const std::string path = std::string(dump) + "-" + std::to_string(g.frame) + "-" + tag + "-" + std::to_string(w) +
                               "x" + std::to_string(h) + "-f" + std::to_string(uint32_t(texture.GetFormat())) + ".raw";
      g.pendingDumps.push_back({buffer, pitch, w, h, path});
    }
  }
  return g.output;
}

void shutdown() noexcept {
  g = {};
  s_unavailable.store(false, std::memory_order_relaxed);
}
} // namespace aurora::webgpu::scene_fx
