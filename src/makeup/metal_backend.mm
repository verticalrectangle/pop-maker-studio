// metal_backend.mm — the makeup passes on Metal (docs/MAKEUP.md). Everything
// that decides what a frame looks like is in frame.cpp, regions.cpp and
// shaders/makeup/; this file owns buffers, targets and pass order.
//
// Built for tile GPUs: no target is ever loaded back into tile memory, the
// photo, the face and everything over it share one render pass, and depth
// never leaves the tile.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "makeup.h"
#include "arkit_eyes.h"                  // arkit_eyes_note_used
#include "passes.h"
#include "regions.h"
#include "generated/arkit_canonical.h"
#include "generated/makeup_msl.h"
#include <TargetConditionals.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace makeup {
namespace {

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// Buffer slots after the uniforms (tools/transpile_makeup.py).
enum { kFrameSlot, kPassSlot, kPos, kNrm, kUv, kCanon, kFlat = kPos };
constexpr NSUInteger kAlign = 256;       // of a constant buffer's offset, on every GPU
constexpr NSUInteger round_up(NSUInteger n) { return (n + kAlign - 1) / kAlign * kAlign; }

// What a frame writes, laid out in one buffer; screen geometry of any length last.
constexpr NSUInteger kPosAt = round_up(sizeof(FrameUniforms)), kNrmAt = kPosAt + sizeof(FrameBuilder::pos),
                     kFlatAt = kNrmAt + sizeof(FrameBuilder::nrm);

struct Pipelines {
    id<MTLRenderPipelineState> tone, mean, prep, blur, copy, face, liner, lash, lips;
    id<MTLDepthStencilState> depth_off, depth_face, depth_lash;
    id<MTLSamplerState> sampler;
    id<MTLBuffer> head, index;           // uv then canonical positions; triangles
    bool ok = false;
};

std::shared_ptr<Pipelines> build_pipelines(id<MTLDevice> dev) {
    auto p = std::make_shared<Pipelines>();
    const size_t n = std::size(kMakeupMsl);
    std::vector<id<MTLFunction>> made(n);
    __strong id<MTLFunction>* out = made.data();
    dispatch_apply(n, DISPATCH_APPLY_AUTO, ^(size_t i) {
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kMakeupMsl[i].source) options:nil error:&err];
        out[i] = [lib newFunctionWithName:@(kMakeupMsl[i].entry)];
        if (!out[i]) NSLog(@"[makeup] %s: %@", kMakeupMsl[i].entry, err);
    });
    auto fn = [&](const std::string& name) -> id<MTLFunction> {
        for (size_t i = 0; i < n; ++i) if (name == kMakeupMsl[i].entry) return made[i];
        return nil;
    };

    MTLVertexDescriptor* mesh = [MTLVertexDescriptor new];
    const struct { MTLVertexFormat format; NSUInteger stride; } attrs[] = {
        {MTLVertexFormatFloat3, 12}, {MTLVertexFormatFloat3, 12}, {MTLVertexFormatFloat2, 8}, {MTLVertexFormatFloat3, 12}};
    for (NSUInteger i = 0; i < 4; ++i) {
        mesh.attributes[i].format = attrs[i].format;
        mesh.attributes[i].bufferIndex = kPos + i;
        mesh.layouts[kPos + i].stride = attrs[i].stride;
    }
    MTLVertexDescriptor* flat = [MTLVertexDescriptor new];
    for (NSUInteger i = 0; i < 2; ++i) {
        flat.attributes[i].format = MTLVertexFormatFloat4;
        flat.attributes[i].offset = i ? offsetof(FlatVertex, a) : offsetof(FlatVertex, clip);
        flat.attributes[i].bufferIndex = kFlat;
    }
    flat.layouts[kFlat].stride = sizeof(FlatVertex);

    enum Over { kReplace, kBlend };
    p->ok = true;
    auto pso = [&](const char* name, const char* vert, MTLVertexDescriptor* layout, MTLPixelFormat color,
                   int colors, bool depth, Over over) -> id<MTLRenderPipelineState> {
        MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
        d.label = @(name);
        d.vertexFunction = fn(std::string("mk_") + vert + "_vert");
        d.fragmentFunction = fn(std::string("mk_") + name + "_frag");
        d.vertexDescriptor = layout;
        for (NSUInteger i = 0; i < (NSUInteger)colors; ++i) d.colorAttachments[i].pixelFormat = color;
        if (depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        if (over == kBlend) {
            MTLRenderPipelineColorAttachmentDescriptor* c = d.colorAttachments[0];
            c.blendingEnabled = YES;
            c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = MTLBlendFactorOne;
            c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        }
        NSError* err = nil;
        id<MTLRenderPipelineState> s =
            d.vertexFunction && d.fragmentFunction ? [dev newRenderPipelineStateWithDescriptor:d error:&err] : nil;
        if (!s) { NSLog(@"[makeup] %s: %@", name, err); p->ok = false; }
        return s;
    };
    constexpr MTLPixelFormat kWork = MTLPixelFormatRGBA16Float, kPicture = MTLPixelFormatBGRA8Unorm;
    p->tone  = pso("tone", "mesh", mesh, kWork, 1, false, kReplace);
    p->mean  = pso("mean", "screen", nil, kWork, 1, false, kReplace);
    p->prep  = pso("prep", "mesh", mesh, kWork, 2, false, kReplace);
    p->blur  = pso("blur", "screen", nil, kWork, 1, false, kReplace);
    p->copy  = pso("copy", "screen", nil, kPicture, 1, true, kReplace);
    p->face  = pso("face", "mesh", mesh, kPicture, 1, true, kReplace);
    p->liner = pso("liner", "flat", flat, kPicture, 1, true, kBlend);
    p->lash  = pso("lash", "flat", flat, kPicture, 1, true, kBlend);
    p->lips  = pso("lips", "flat", flat, kPicture, 1, true, kBlend);

    auto depth = [&](MTLCompareFunction compare, bool write) {
        MTLDepthStencilDescriptor* d = [MTLDepthStencilDescriptor new];
        d.depthCompareFunction = compare;
        d.depthWriteEnabled = write;
        return [dev newDepthStencilStateWithDescriptor:d];
    };
    p->depth_off  = depth(MTLCompareFunctionAlways, false);
    p->depth_face = depth(MTLCompareFunctionLess, true);          // folded lids overlap themselves
    p->depth_lash = depth(MTLCompareFunctionLessEqual, false);    // a turned head hides the far lashes

    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];        // clamps to the edge by default
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterLinear;
    p->sampler = [dev newSamplerStateWithDescriptor:sd];

    p->head = [dev newBufferWithLength:sizeof(k_arkit_uv) + sizeof(k_arkit_canonical) options:MTLResourceStorageModeShared];
    std::memcpy(p->head.contents, k_arkit_uv, sizeof(k_arkit_uv));
    std::memcpy((char*)p->head.contents + sizeof(k_arkit_uv), k_arkit_canonical, sizeof(k_arkit_canonical));
    p->index = [dev newBufferWithBytes:k_arkit_tris length:sizeof(k_arkit_tris) options:MTLResourceStorageModeShared];
    Regions().bake(Look{});              // measures the canonical head, once for every view
    return p;
}

// ── Cost ─────────────────────────────────────────────────────────────────────
struct Series {
    std::array<float, 120> v{};
    size_t n = 0;
    void add(double x) { v[n++ % v.size()] = (float)x; }
    void report(json& out, const std::string& name) const {
        if (!n) return;
        std::vector<float> s(v.begin(), v.begin() + (std::ptrdiff_t)std::min(n, v.size()));
        std::sort(s.begin(), s.end());
        out[name] = s[s.size() / 2];
        out[name + "_p95"] = s[s.size() * 95 / 100];
    }
};

struct Meter {
    std::mutex mtx;                      // GPU times arrive on Metal's own thread
    Series cpu, gpu, frame, bake;
    uint64_t frames = 0;
};
Meter& meter() {
    static Meter m;
    return m;
}

// GPU ticks have no fixed unit; two readings against the CPU clock give it.
class GpuClock {
public:
    void start(id<MTLDevice> dev) { t0_ = Clock::now(); g0_ = now(dev); }
    double ms(id<MTLDevice> dev, uint64_t ticks) {
        if (ms_per_tick_ == 0.0) {
            const double wall = ms_since(t0_);
            const uint64_t g = now(dev);
            if (wall < 50.0 || g <= g0_) return -1.0;
            const double k = wall / (double)(g - g0_);
            if (wall > 2000.0) ms_per_tick_ = k;
            return (double)ticks * k;
        }
        return (double)ticks * ms_per_tick_;
    }
private:
    static uint64_t now(id<MTLDevice> dev) {
        MTLTimestamp cpu = 0, gpu = 0;
        [dev sampleTimestamps:&cpu gpuTimestamp:&gpu];
        return gpu;
    }
    Clock::time_point t0_;
    uint64_t g0_ = 0;
    double ms_per_tick_ = 0.0;           // 0 until the readings are 2 s apart
};

// ── Renderer ─────────────────────────────────────────────────────────────────
struct Slot {
    id<MTLBuffer> data;
    id<MTLCounterSampleBuffer> times;    // nil where passes cannot be timed
};

// One RenderOptions::slot, used by one thread at a time.
struct View {
    id<MTLDevice> dev;
    int w = 0, h = 0;
    id<MTLTexture> tone, prep, aux, tmp, blur, wide_tmp, wide, depth;
    id<MTLTexture> means[2];             // kept from frame to frame
    int mean_at = 0;                     // which of the two holds the latest
    id<MTLTexture> masks[Regions::kAtlases];
    FrameBuilder frame;
    Regions regions;
    uint64_t baked = 0;                  // revision the masks belong to

    id<MTLTexture> texture(TargetSize s, MTLPixelFormat format, bool mips, MTLTextureUsage usage, MTLStorageMode storage) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                     width:(NSUInteger)s.w
                                                                                    height:(NSUInteger)s.h
                                                                                 mipmapped:mips];
        d.usage = usage;
        d.storageMode = storage;
        return [dev newTextureWithDescriptor:d];
    }

    void resize(int nw, int nh) {
        if (w == nw && h == nh) return;
        w = nw; h = nh;
        auto work = [&](TargetSize s, bool mips) {
            return texture(s, MTLPixelFormatRGBA16Float, mips,
                           MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate);
        };
        auto target = [&](int k, bool mips) { return work(scaled(w, h, k), mips); };
        if (!means[0]) for (id<MTLTexture> __strong& t : means) t = work(kMeans, false);
        tone = target(kCoarse, true);
        prep = target(kFine, true);
        aux = target(kFine, true);
        tmp = target(kFine, false);
        blur = target(kFine, false);
        wide_tmp = target(kCoarse, false);
        wide = target(kCoarse, false);
        MTLStorageMode tile = MTLStorageModePrivate;
#if !TARGET_OS_SIMULATOR
        if ([dev supportsFamily:MTLGPUFamilyApple1]) tile = MTLStorageModeMemoryless;
#endif
        depth = texture({w, h}, MTLPixelFormatDepth32Float, false, MTLTextureUsageRenderTarget, tile);
    }

    // Masks travel in the command buffer, so frames already in flight keep theirs.
    void upload_masks(id<MTLCommandBuffer> cb, unsigned dirty) {
        if (!dirty) return;
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        for (int a = 0; a < Regions::kAtlases; ++a) {
            if (!(dirty & (1u << a))) continue;
            const NSUInteger n = (NSUInteger)Regions::size((Regions::Atlas)a);
            const bool one = a == Regions::kFreckles;
            if (!masks[a])
                masks[a] = texture({(int)n, (int)n}, one ? MTLPixelFormatR8Unorm : MTLPixelFormatRGBA8Unorm, one,
                                   one ? MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead,
                                   MTLStorageModePrivate);
            const NSUInteger row = n * (one ? 1 : 4);
            [e copyFromBuffer:[dev newBufferWithBytes:regions.pixels((Regions::Atlas)a) length:row * n
                                              options:MTLResourceStorageModeShared]
                         sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * n
                           sourceSize:MTLSizeMake(n, n, 1)
                            toTexture:masks[a] destinationSlice:0 destinationLevel:0
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
            if (one) [e generateMipmapsForTexture:masks[a]];
        }
        [e endEncoding];
    }
};

constexpr int kViews = 3;
struct Renderer {
    id<MTLDevice> dev;
    std::shared_future<std::shared_ptr<Pipelines>> pipelines;
    id<MTLCounterSet> timestamps;        // nil where passes cannot be timed
    GpuClock clock;                      // guarded by the meter's mutex
    std::unique_ptr<View> views[kViews];

    // Slots the GPU is done with. A frame takes one or makes another, so any
    // number of frames can be in flight and none is ever written while read.
    std::mutex slots_mtx;
    std::vector<Slot> slots;

    Slot take_slot(NSUInteger bytes) {
        Slot s;
        {
            std::lock_guard<std::mutex> lk(slots_mtx);
            if (!slots.empty()) { s = slots.back(); slots.pop_back(); }
        }
        if (s.data.length < bytes)       // room to spare: the lash count changes with a slider
            s.data = [dev newBufferWithLength:bytes + bytes / 4
                                      options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
        if (!s.times && timestamps) {
            MTLCounterSampleBufferDescriptor* d = [MTLCounterSampleBufferDescriptor new];
            d.counterSet = timestamps;
            d.sampleCount = 2;
            d.storageMode = MTLStorageModeShared;
            s.times = [dev newCounterSampleBufferWithDescriptor:d error:nil];
        }
        return s;
    }
};

std::mutex g_mtx;                        // creation only
std::shared_ptr<Renderer> g;

std::shared_ptr<Renderer> renderer(id<MTLDevice> dev) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g) return g;
    g = std::make_shared<Renderer>();
    g->dev = dev;
    if ([dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary])
        for (id<MTLCounterSet> s in dev.counterSets)
            if ([s.name isEqualToString:MTLCommonCounterSetTimestamp]) g->timestamps = s;
    if (g->timestamps) g->clock.start(dev);
    for (auto& v : g->views) { v = std::make_unique<View>(); v->dev = dev; }
    auto promise = std::make_shared<std::promise<std::shared_ptr<Pipelines>>>();
    g->pipelines = promise->get_future().share();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        promise->set_value(build_pipelines(dev));
    });
    return g;
}

}  // namespace

void metal_warm_up(id<MTLDevice> device) { renderer(device); }

bool metal_encode(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst, const ARKitFace3D& face,
                  const std::string& look_id, const RenderOptions& opt, const char** status) {
    auto say = [&](const char* s) { if (status) *status = s; };
    const int w = (int)dst.width, h = (int)dst.height;
    if (!face.valid || w < 16 || h < 16) { say("no_face"); return false; }
    const auto snap = snapshot(look_id);
    if (!snap) { say("look_missing"); return false; }
    const auto r = renderer(cb.device);
    const auto shared = r->pipelines.get();
    const Pipelines& p = *shared;
    if (!p.ok) { say("pso_failed"); return false; }
    const auto begun = Clock::now();
    const int view = std::clamp(opt.slot, 0, kViews - 1);
    View& v = *r->views[view];
    v.resize(w, h);
    arkit_eyes_note_used(face.t);

    double bake_ms = -1.0;
    if (v.baked != snap->revision) {
        const unsigned dirty = v.regions.bake(snap->look);
        v.baked = snap->revision;
        bake_ms = ms_since(begun);
        v.upload_masks(cb, dirty);
    }

    Look solo;
    FrameBuilder& f = v.frame;
    f.build(face, look_to_draw(*snap, opt, solo), opt, {w, h, false});
    const PassTable passes = make_passes(f, w, h);

    const Slot slot = r->take_slot(kFlatAt + f.flat.size() * sizeof(FlatVertex));
    char* data = (char*)slot.data.contents;
    std::memcpy(data, &f.u, sizeof(f.u));
    std::memcpy(data + kPosAt, f.pos, sizeof(f.pos));
    std::memcpy(data + kNrmAt, f.nrm, sizeof(f.nrm));
    if (!f.flat.empty()) std::memcpy(data + kFlatAt, f.flat.data(), f.flat.size() * sizeof(FlatVertex));

    // `first` and `last` bracket the passes for the timer.
    auto begin = [&](MTLRenderPassDescriptor* d, bool first, bool last) {
        if (slot.times && (first || last)) {
            MTLRenderPassSampleBufferAttachmentDescriptor* s = d.sampleBufferAttachments[0];
            s.sampleBuffer = slot.times;
            s.startOfVertexSampleIndex = first ? 0 : MTLCounterDontSample;
            s.endOfVertexSampleIndex = MTLCounterDontSample;
            s.startOfFragmentSampleIndex = MTLCounterDontSample;
            s.endOfFragmentSampleIndex = last ? 1 : MTLCounterDontSample;
        }
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
        [e setVertexBuffer:slot.data offset:0 atIndex:kFrameSlot];
        [e setFragmentBuffer:slot.data offset:0 atIndex:kFrameSlot];
        return e;
    };
    auto target = [](std::initializer_list<id<MTLTexture>> colors, MTLLoadAction load) {
        MTLRenderPassDescriptor* d = [MTLRenderPassDescriptor renderPassDescriptor];
        NSUInteger i = 0;
        for (id<MTLTexture> t : colors) {
            d.colorAttachments[i].texture = t;
            d.colorAttachments[i].loadAction = load;
            d.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
            d.colorAttachments[i++].storeAction = MTLStoreActionStore;
        }
        return d;
    };
    auto use = [&](id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> pso,
                   std::initializer_list<id<MTLTexture>> textures) {
        [e setRenderPipelineState:pso];
        NSUInteger i = 0;
        for (id<MTLTexture> t : textures) {
            [e setFragmentTexture:t atIndex:i];
            [e setFragmentSamplerState:p.sampler atIndex:i++];
        }
    };
    auto pass_uniforms = [&](id<MTLRenderCommandEncoder> e, PassId id) {
        [e setFragmentBytes:&passes.at[id] length:sizeof(PassUniforms) atIndex:kPassSlot];
    };
    auto draw_mesh = [&](id<MTLRenderCommandEncoder> e) {
        [e setVertexBuffer:slot.data offset:kPosAt atIndex:kPos];
        [e setVertexBuffer:slot.data offset:kNrmAt atIndex:kNrm];
        [e setVertexBuffer:p.head offset:0 atIndex:kUv];
        [e setVertexBuffer:p.head offset:sizeof(k_arkit_uv) atIndex:kCanon];
        [e setFrontFacingWinding:MTLWindingCounterClockwise];
        [e setCullMode:MTLCullModeBack];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:ARKIT_NTRI * 3
                       indexType:MTLIndexTypeUInt16 indexBuffer:p.index indexBufferOffset:0];
        [e setCullMode:MTLCullModeNone];
    };
    auto draw_screen = [](id<MTLRenderCommandEncoder> e) {
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    };
    auto mipmap = [&](std::initializer_list<id<MTLTexture>> textures) {
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        for (id<MTLTexture> t : textures) [e generateMipmapsForTexture:t];
        [e endEncoding];
    };

    // ── What the skin looks like ──
    id<MTLRenderCommandEncoder> e = begin(target({v.tone}, MTLLoadActionClear), true, false);
    use(e, p.tone, {src});
    pass_uniforms(e, kTonePass);
    draw_mesh(e);
    [e endEncoding];
    mipmap({v.tone});

    id<MTLTexture> last = v.means[v.mean_at], mean = v.means[v.mean_at ^= 1];
    e = begin(target({mean}, MTLLoadActionDontCare), false, false);
    use(e, p.mean, {src, v.tone, last});
    draw_screen(e);
    [e endEncoding];

    e = begin(target({v.prep, v.aux}, MTLLoadActionClear), false, false);
    use(e, p.prep, {src, mean, v.masks[Regions::kSkin]});
    pass_uniforms(e, kPrepPass);
    draw_mesh(e);
    [e endEncoding];
    mipmap({v.prep, v.aux});

    const struct { id<MTLTexture> from, to; PassId pass; } blurs[] = {
        {v.prep, v.tmp, kBlurX}, {v.tmp, v.blur, kBlurY},
        {v.prep, v.wide_tmp, kWideX}, {v.wide_tmp, v.wide, kWideY}};
    for (const auto& b : blurs) {
        e = begin(target({b.to}, MTLLoadActionDontCare), false, false);
        use(e, p.blur, {b.from});
        pass_uniforms(e, b.pass);
        draw_screen(e);
        [e endEncoding];
    }

    // ── The face, then what is drawn over it ──
    MTLRenderPassDescriptor* d = target({dst}, MTLLoadActionDontCare);    // the copy covers it
    d.depthAttachment.texture = v.depth;
    d.depthAttachment.loadAction = MTLLoadActionClear;
    d.depthAttachment.clearDepth = 1.0;
    d.depthAttachment.storeAction = MTLStoreActionDontCare;
    e = begin(d, false, true);
    [e setDepthStencilState:p.depth_off];
    use(e, p.copy, {src});
    draw_screen(e);

    [e setDepthStencilState:p.depth_face];
    use(e, p.face, {src, v.prep, v.blur, v.wide, mean, v.aux, v.masks[Regions::kSkin],
                    v.masks[Regions::kLids], v.masks[Regions::kGlow], v.masks[Regions::kFreckles]});
    draw_mesh(e);

    [e setVertexBuffer:slot.data offset:kFlatAt atIndex:kFlat];
    auto draw_flat = [&](FrameBuilder::Range n) {
        if (n.count) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:(NSUInteger)n.first vertexCount:(NSUInteger)n.count];
    };
    [e setDepthStencilState:p.depth_off];
    use(e, p.liner, {v.blur, v.wide, mean});
    draw_flat(f.eyes);
    [e setDepthStencilState:p.depth_lash];
    use(e, p.lash, {});
    draw_flat(f.lashes);
    [e setDepthStencilState:p.depth_off];
    use(e, p.lips, {src, v.wide, mean});
    draw_flat(f.lips);
    [e endEncoding];

    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (view == 0 && done.GPUEndTime > done.GPUStartTime) {
            Meter& m = meter();
            std::lock_guard<std::mutex> lk(m.mtx);
            m.frame.add((done.GPUEndTime - done.GPUStartTime) * 1e3);
        }
        if (view == 0 && slot.times && done.status == MTLCommandBufferStatusCompleted) {
            NSData* raw = [slot.times resolveCounterRange:NSMakeRange(0, 2)];
            MTLCounterResultTimestamp t[2] = {};
            if (raw.length >= sizeof(t)) std::memcpy(t, raw.bytes, sizeof(t));
            if (t[0].timestamp != MTLCounterErrorValue && t[1].timestamp != MTLCounterErrorValue &&
                t[1].timestamp > t[0].timestamp) {
                Meter& m = meter();
                std::lock_guard<std::mutex> lk(m.mtx);
                const double ms = r->clock.ms(r->dev, t[1].timestamp - t[0].timestamp);
                if (ms >= 0.0) m.gpu.add(ms);
            }
        }
        std::lock_guard<std::mutex> lk(r->slots_mtx);
        r->slots.push_back(slot);
    }];
    if (view == 0) {
        Meter& m = meter();
        std::lock_guard<std::mutex> lk(m.mtx);
        m.cpu.add(ms_since(begun));
        if (bake_ms >= 0.0) m.bake.add(bake_ms);
        ++m.frames;
    }
    say("applied");
    return true;
}

json metal_stats() {
    Meter& m = meter();
    std::lock_guard<std::mutex> lk(m.mtx);
    json out = {{"frames", m.frames}};
    m.cpu.report(out, "cpu_ms");
    m.gpu.report(out, "gpu_ms");
    m.frame.report(out, "frame_gpu_ms");
    m.bake.report(out, "bake_ms");
    return out;
}

}  // namespace makeup
