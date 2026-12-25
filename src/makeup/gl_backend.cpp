// gl_backend.cpp — the makeup passes on desktop OpenGL 3.3 (docs/MAKEUP.md).
// Everything that decides what a frame looks like is in frame.cpp, regions.cpp
// and shaders/makeup/; this file owns buffers, targets and pass order.
//
// Images are stored top row first, so window y counts down the picture: clip y
// is flipped by FrameBuilder and front faces wind clockwise.
#include "arkit_eyes.h"          // arkit_eyes_note_used
#include "frame.h"
#include "gl_compat.h"
#include "makeup_shaders.h"      // generated from shaders/makeup
#include "regions.h"
#include "generated/arkit_canonical.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>

namespace makeup {
namespace {

constexpr int kUnits = 12;       // texture units used, counted from 0

struct Tex { GLuint id = 0; int w = 0, h = 0, levels = 1; };

struct Program {
    GLuint id = 0;
    bool build(const char* name, const char* vert, const char* frag, std::initializer_list<const char*> samplers) {
        auto compile = [&](GLenum type, const char* body) {
            const char* src[] = {"#version 330 core\n", kShaderCommon, "\n", body};
            const GLuint s = glCreateShader(type);
            glShaderSource(s, 4, src, nullptr);
            glCompileShader(s);
            GLint ok = 0;
            glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[2048];
                glGetShaderInfoLog(s, sizeof(log), nullptr, log);
                fprintf(stderr, "[makeup] %s: %s\n", name, log);
            }
            return s;
        };
        const GLuint v = compile(GL_VERTEX_SHADER, vert), f = compile(GL_FRAGMENT_SHADER, frag);
        id = glCreateProgram();
        glAttachShader(id, v);
        glAttachShader(id, f);
        glLinkProgram(id);
        glDeleteShader(v);
        glDeleteShader(f);
        GLint ok = 0;
        glGetProgramiv(id, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[2048];
            glGetProgramInfoLog(id, sizeof(log), nullptr, log);
            fprintf(stderr, "[makeup] %s: %s\n", name, log);
            return false;
        }
        for (const auto& [block, slot] : {std::pair{"Frame", 0u}, std::pair{"Pass", 1u}}) {
            const GLuint i = glGetUniformBlockIndex(id, block);
            if (i != GL_INVALID_INDEX) glUniformBlockBinding(id, i, slot);
        }
        glUseProgram(id);
        int unit = 0;
        for (const char* s : samplers) glUniform1i(glGetUniformLocation(id, s), unit++);
        return true;
    }
};

struct Programs { Program tone, prep, blur, copy, face, liner, lash, lips; };

// One RenderOptions::slot.
struct Context {
    GLuint mesh_vao = 0, flat_vao = 0, empty_vao = 0;
    GLuint pos = 0, nrm = 0, fixed = 0, index = 0, flat = 0, frame_ubo = 0, pass_ubo = 0;
    GLuint fbo = 0, depth = 0;
    GLint  ubo_align = 256;
    Tex tone_t, prep_t, aux_t, tmp_t, blur_t, wide_tmp_t, wide_t, masks[Regions::kAtlases];
    int w = 0, h = 0;
    FrameBuilder frame;
    Regions regions;
    uint64_t baked = 0;          // revision the masks belong to
};
constexpr int kSlots = 3;
std::unique_ptr<Programs> g_programs;
std::unique_ptr<Context> g_slot[kSlots];
bool g_failed = false;

// Everything the passes touch, put back on scope exit: the caller is in the
// middle of drawing a UI.
struct StateGuard {
    GLint program, vao, vbo, ubo, ubo0, ubo1, draw, read, rbo, unit, viewport[4], front, cull_mode, depth_func;
    GLint blend[4], equation[2], unpack_align, unpack_row, unpack_buf, tex[kUnits], sampler[kUnits];
    GLboolean caps[7], depth_mask, color_mask[4];
    GLfloat clear[4];
    static constexpr GLenum kCaps[7] = {GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_SCISSOR_TEST,
                                        GL_STENCIL_TEST, GL_FRAMEBUFFER_SRGB, GL_PRIMITIVE_RESTART};
    StateGuard() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &vbo);
        glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &ubo);
        glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, 0, &ubo0);
        glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, 1, &ubo1);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &rbo);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_FRONT_FACE, &front);
        glGetIntegerv(GL_CULL_FACE_MODE, &cull_mode);
        glGetIntegerv(GL_DEPTH_FUNC, &depth_func);
        glGetIntegerv(GL_BLEND_SRC_RGB, &blend[0]);
        glGetIntegerv(GL_BLEND_DST_RGB, &blend[1]);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend[2]);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &blend[3]);
        glGetIntegerv(GL_BLEND_EQUATION_RGB, &equation[0]);
        glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &equation[1]);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_align);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &unpack_row);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buf);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
        glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
        glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
        for (int i = 0; i < 7; ++i) caps[i] = glIsEnabled(kCaps[i]);
        for (int i = 0; i < kUnits; ++i) {
            glActiveTexture(GL_TEXTURE0 + (GLenum)i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex[i]);
            glGetIntegerv(GL_SAMPLER_BINDING, &sampler[i]);
            glBindSampler((GLuint)i, 0);
        }
        for (GLenum c : kCaps) glDisable(c);
        glBlendEquation(GL_FUNC_ADD);
        glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.f, 0.f, 0.f, 0.f);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    ~StateGuard() {
        for (int i = 0; i < kUnits; ++i) {
            glActiveTexture(GL_TEXTURE0 + (GLenum)i);
            glBindTexture(GL_TEXTURE_2D, (GLuint)tex[i]);
            glBindSampler((GLuint)i, (GLuint)sampler[i]);
        }
        glActiveTexture((GLenum)unit);
        for (int i = 0; i < 7; ++i) if (caps[i]) glEnable(kCaps[i]); else glDisable(kCaps[i]);
        glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_align);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, unpack_row);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)unpack_buf);
        glClearColor(clear[0], clear[1], clear[2], clear[3]);
        glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
        glDepthMask(depth_mask);
        glDepthFunc((GLenum)depth_func);
        glCullFace((GLenum)cull_mode);
        glFrontFace((GLenum)front);
        glBlendEquationSeparate((GLenum)equation[0], (GLenum)equation[1]);
        glBlendFuncSeparate((GLenum)blend[0], (GLenum)blend[1], (GLenum)blend[2], (GLenum)blend[3]);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)rbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)draw);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, (GLuint)ubo0);
        glBindBufferBase(GL_UNIFORM_BUFFER, 1, (GLuint)ubo1);
        glBindBuffer(GL_UNIFORM_BUFFER, (GLuint)ubo);
        glBindVertexArray((GLuint)vao);
        glBindBuffer(GL_ARRAY_BUFFER, (GLuint)vbo);
        glUseProgram((GLuint)program);
    }
};

Tex make_tex(int w, int h, GLenum internal, GLenum format, GLenum type, bool mips) {
    Tex t;
    t.w = std::max(w, 1); t.h = std::max(h, 1);
    if (mips) t.levels = 1 + (int)std::floor(std::log2((float)std::max(t.w, t.h)));
    glGenTextures(1, &t.id);
    glBindTexture(GL_TEXTURE_2D, t.id);
    for (int l = 0; l < t.levels; ++l)
        glTexImage2D(GL_TEXTURE_2D, l, (GLint)internal, std::max(t.w >> l, 1), std::max(t.h >> l, 1), 0,
                     format, type, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, t.levels - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mips ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}
void drop(Tex& t) { if (t.id) glDeleteTextures(1, &t.id); t = Tex{}; }

void attribute(GLuint buffer, GLuint slot, int n, int stride, size_t offset) {
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glEnableVertexAttribArray(slot);
    glVertexAttribPointer(slot, n, GL_FLOAT, GL_FALSE, stride, (const void*)offset);
}

bool build(Programs& p) {
    bool ok = p.tone.build("tone", kShaderMeshVert, kShaderToneFrag, {"u_src"});
    ok &= p.prep.build("prep", kShaderMeshVert, kShaderPrepFrag, {"u_src", "u_tone", "u_skin_map"});
    ok &= p.blur.build("blur", kShaderScreenVert, kShaderBlurFrag, {"u_src"});
    ok &= p.copy.build("copy", kShaderScreenVert, kShaderCopyFrag, {"u_src"});
    ok &= p.face.build("face", kShaderMeshVert, kShaderFaceFrag,
                       {"u_src", "u_prep", "u_blur", "u_wide", "u_tone", "u_aux",
                        "u_skin_map", "u_lid_map", "u_glow_map", "u_freckles"});
    ok &= p.liner.build("liner", kShaderFlatVert, kShaderLinerFrag, {"u_blur", "u_wide", "u_tone"});
    ok &= p.lash.build("lash", kShaderFlatVert, kShaderLashFrag, {});
    ok &= p.lips.build("lips", kShaderFlatVert, kShaderLipsFrag, {"u_src", "u_wide", "u_tone", "u_aux"});
    return ok;
}

void init(Context& c) {
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &c.ubo_align);
    glGenFramebuffers(1, &c.fbo);
    glGenRenderbuffers(1, &c.depth);
    for (GLuint* b : {&c.pos, &c.nrm, &c.fixed, &c.index, &c.flat, &c.frame_ubo, &c.pass_ubo}) glGenBuffers(1, b);
    for (GLuint* v : {&c.mesh_vao, &c.flat_vao, &c.empty_vao}) glGenVertexArrays(1, v);

    glBindVertexArray(c.mesh_vao);
    glBindBuffer(GL_ARRAY_BUFFER, c.fixed);
    glBufferData(GL_ARRAY_BUFFER, sizeof(k_arkit_uv) + sizeof(k_arkit_canonical), nullptr, GL_STATIC_DRAW);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(k_arkit_uv), k_arkit_uv);
    glBufferSubData(GL_ARRAY_BUFFER, sizeof(k_arkit_uv), sizeof(k_arkit_canonical), k_arkit_canonical);
    attribute(c.pos, 0, 3, 12, 0);
    attribute(c.nrm, 1, 3, 12, 0);
    attribute(c.fixed, 2, 2, 8, 0);
    attribute(c.fixed, 3, 3, 12, sizeof(k_arkit_uv));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, c.index);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(k_arkit_tris), k_arkit_tris, GL_STATIC_DRAW);
    glBindVertexArray(c.flat_vao);
    attribute(c.flat, 0, 4, sizeof(FlatVertex), offsetof(FlatVertex, clip));
    attribute(c.flat, 1, 4, sizeof(FlatVertex), offsetof(FlatVertex, a));

    for (Regions::Atlas a : {Regions::kSkin, Regions::kLids, Regions::kGlow, Regions::kFreckles}) {
        const int n = Regions::size(a);
        const bool one = a == Regions::kFreckles;
        c.masks[a] = make_tex(n, n, one ? GL_R8 : GL_RGBA8, one ? GL_RED : GL_RGBA, GL_UNSIGNED_BYTE, one);
    }
}

void resize(Context& c, int w, int h) {
    if (c.w == w && c.h == h) return;
    c.w = w; c.h = h;
    for (Tex* t : {&c.tone_t, &c.prep_t, &c.aux_t, &c.tmp_t, &c.blur_t, &c.wide_tmp_t, &c.wide_t}) drop(*t);
    auto half = [&](int k, bool mips) { return make_tex(w / k, h / k, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, mips); };
    c.tone_t = half(8, true);
    c.prep_t = half(2, true);
    c.aux_t = half(2, true);
    c.tmp_t = half(2, false);
    c.blur_t = half(2, false);
    c.wide_tmp_t = half(8, false);
    c.wide_t = half(8, false);
    glBindRenderbuffer(GL_RENDERBUFFER, c.depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
}

void bind_textures(std::initializer_list<GLuint> ids) {
    GLenum unit = GL_TEXTURE0;
    for (GLuint id : ids) { glActiveTexture(unit++); glBindTexture(GL_TEXTURE_2D, id); }
}
void mipmap(const Tex& t) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t.id);
    glGenerateMipmap(GL_TEXTURE_2D);
}

void target(const Context& c, std::initializer_list<GLuint> colors, int w, int h, bool depth) {
    glBindFramebuffer(GL_FRAMEBUFFER, c.fbo);
    GLenum bufs[2] = {GL_NONE, GL_NONE};
    int n = 0;
    for (GLuint id : colors) {
        bufs[n] = GL_COLOR_ATTACHMENT0 + (GLenum)n;
        glFramebufferTexture2D(GL_FRAMEBUFFER, bufs[n++], GL_TEXTURE_2D, id, 0);
    }
    if (n < 2) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth ? c.depth : 0);
    glDrawBuffers(n, bufs);
    glViewport(0, 0, w, h);
}

void upload(GLenum kind, GLuint buffer, const void* data, size_t bytes) {
    glBindBuffer(kind, buffer);
    glBufferData(kind, (GLsizeiptr)bytes, data, GL_STREAM_DRAW);
}

}  // namespace

bool gl_render(unsigned src_tex, unsigned dst_tex, int w, int h, const ARKitFace3D& face,
               const std::string& look_id, const RenderOptions& opt, const char** status) {
    auto say = [&](const char* s) { if (status) *status = s; };
    if (!face.valid || w < 16 || h < 16) { say("no_face"); return false; }
    const auto snap = snapshot(look_id);
    if (!snap) { say("look_missing"); return false; }
    if (g_failed) { say("gl_failed"); return false; }
    const StateGuard guard;
    if (!g_programs) {
        g_programs = std::make_unique<Programs>();
        if (!build(*g_programs)) { g_failed = true; g_programs.reset(); say("gl_failed"); return false; }
    }
    const Programs& prog = *g_programs;
    auto& held = g_slot[std::clamp(opt.slot, 0, kSlots - 1)];
    if (!held) { held = std::make_unique<Context>(); init(*held); }
    Context& c = *held;
    resize(c, w, h);
    arkit_eyes_note_used(face.t);

    if (c.baked != snap->revision) {
        const unsigned dirty = c.regions.bake(snap->look);
        c.baked = snap->revision;
        for (int a = 0; a < Regions::kAtlases; ++a) {
            if (!(dirty & (1u << a))) continue;
            const Tex& t = c.masks[a];
            const bool one = a == Regions::kFreckles;
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, t.id);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t.w, t.h, one ? GL_RED : GL_RGBA, GL_UNSIGNED_BYTE,
                            c.regions.pixels((Regions::Atlas)a));
            if (one) glGenerateMipmap(GL_TEXTURE_2D);
        }
    }

    Look solo;
    const Look* look = &snap->look;
    if (!opt.solo.empty()) {
        solo = snap->look;
        keep_only(solo, opt.solo);
        look = &solo;
    }
    FrameBuilder& f = c.frame;
    f.build(face, *look, opt, {w, h, true});

    upload(GL_ARRAY_BUFFER, c.pos, f.pos, sizeof(f.pos));
    upload(GL_ARRAY_BUFFER, c.nrm, f.nrm, sizeof(f.nrm));
    if (!f.flat.empty()) upload(GL_ARRAY_BUFFER, c.flat, f.flat.data(), f.flat.size() * sizeof(FlatVertex));
    upload(GL_UNIFORM_BUFFER, c.frame_ubo, &f.u, sizeof(f.u));
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, c.frame_ubo);

    // One aligned slot of pass uniforms each.
    auto pass_uniforms = [](const Tex& t, float dx, float dy, float range, float level) {
        PassUniforms p;
        p.target = {1.f / (float)t.w, 1.f / (float)t.h, dx / (float)t.w, dy / (float)t.h};
        p.blur = {range, level, 0.f, 0.f};
        return p;
    };
    // A blur tap is a third of its sigma, never under half a texel.
    const float tap = std::max(f.skin_sigma_px / 3.f, 0.5f), wtap = std::max(f.wide_sigma_px / 3.f, 0.5f);
    const PassUniforms passes[] = {
        pass_uniforms(c.tone_t, 0, 0, 0, 0),          pass_uniforms(c.prep_t, 0, 0, 0, 0),
        pass_uniforms(c.tmp_t, tap, 0, 0.14f, 0),     pass_uniforms(c.blur_t, 0, tap, 0.14f, 0),
        pass_uniforms(c.wide_tmp_t, wtap, 0, 0, 2),   pass_uniforms(c.wide_t, 0, wtap, 0, 0)};
    const size_t slot = (sizeof(PassUniforms) + (size_t)c.ubo_align - 1) / (size_t)c.ubo_align * (size_t)c.ubo_align;
    glBindBuffer(GL_UNIFORM_BUFFER, c.pass_ubo);
    glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)(slot * std::size(passes)), nullptr, GL_STREAM_DRAW);
    for (size_t i = 0; i < std::size(passes); ++i)
        glBufferSubData(GL_UNIFORM_BUFFER, (GLintptr)(slot * i), sizeof(PassUniforms), &passes[i]);
    auto use = [&](const Program& p, int pass) {
        glUseProgram(p.id);
        if (pass >= 0)
            glBindBufferRange(GL_UNIFORM_BUFFER, 1, c.pass_ubo, (GLintptr)(slot * (size_t)pass), sizeof(PassUniforms));
    };
    auto draw_mesh = [&] {
        glBindVertexArray(c.mesh_vao);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CW);
        glDrawElements(GL_TRIANGLES, ARKIT_NTRI * 3, GL_UNSIGNED_SHORT, nullptr);
        glDisable(GL_CULL_FACE);
    };
    auto draw_screen = [&] {
        glBindVertexArray(c.empty_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    };

    // ── What the skin looks like ──
    target(c, {c.tone_t.id}, c.tone_t.w, c.tone_t.h, false);
    glClear(GL_COLOR_BUFFER_BIT);
    use(prog.tone, 0);
    bind_textures({src_tex});
    draw_mesh();
    mipmap(c.tone_t);

    target(c, {c.prep_t.id, c.aux_t.id}, c.prep_t.w, c.prep_t.h, false);
    glClear(GL_COLOR_BUFFER_BIT);
    use(prog.prep, 1);
    bind_textures({src_tex, c.tone_t.id, c.masks[Regions::kSkin].id});
    draw_mesh();
    mipmap(c.prep_t);
    mipmap(c.aux_t);

    const struct { const Tex &from, &to; int pass; } blurs[] = {
        {c.prep_t, c.tmp_t, 2}, {c.tmp_t, c.blur_t, 3}, {c.prep_t, c.wide_tmp_t, 4}, {c.wide_tmp_t, c.wide_t, 5}};
    for (const auto& b : blurs) {
        target(c, {b.to.id}, b.to.w, b.to.h, false);
        use(prog.blur, b.pass);
        bind_textures({b.from.id});
        draw_screen();
    }

    // ── The face, then what is drawn over it ──
    target(c, {dst_tex}, w, h, true);
    glClear(GL_DEPTH_BUFFER_BIT);
    use(prog.copy, -1);
    bind_textures({src_tex});
    draw_screen();

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);                       // folded lids overlap themselves
    use(prog.face, -1);
    bind_textures({src_tex, c.prep_t.id, c.blur_t.id, c.wide_t.id, c.tone_t.id, c.aux_t.id,
                   c.masks[Regions::kSkin].id, c.masks[Regions::kLids].id, c.masks[Regions::kGlow].id,
                   c.masks[Regions::kFreckles].id});
    draw_mesh();
    glDisable(GL_DEPTH_TEST);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBindVertexArray(c.flat_vao);
    auto draw_flat = [](FrameBuilder::Range r) { if (r.count) glDrawArrays(GL_TRIANGLES, r.first, r.count); };
    use(prog.liner, -1);
    bind_textures({c.blur_t.id, c.wide_t.id, c.tone_t.id});
    draw_flat(f.eyes);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);                     // a turned head hides the far lashes
    glDepthMask(GL_FALSE);
    use(prog.lash, -1);
    draw_flat(f.lashes);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    use(prog.lips, -1);
    bind_textures({src_tex, c.wide_t.id, c.tone_t.id, c.aux_t.id});
    draw_flat(f.lips);

    // Leave no caller texture attached to a framebuffer they do not know about.
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    say("applied");
    return true;
}

void gl_shutdown() {
    g_failed = false;
    if (g_programs)
        for (Program* p : {&g_programs->tone, &g_programs->prep, &g_programs->blur, &g_programs->copy,
                           &g_programs->face, &g_programs->liner, &g_programs->lash, &g_programs->lips})
            glDeleteProgram(p->id);
    g_programs.reset();
    for (auto& held : g_slot) {
        if (!held) continue;
        Context& c = *held;
        for (GLuint* b : {&c.pos, &c.nrm, &c.fixed, &c.index, &c.flat, &c.frame_ubo, &c.pass_ubo}) glDeleteBuffers(1, b);
        for (GLuint* v : {&c.mesh_vao, &c.flat_vao, &c.empty_vao}) glDeleteVertexArrays(1, v);
        for (Tex* t : {&c.tone_t, &c.prep_t, &c.aux_t, &c.tmp_t, &c.blur_t, &c.wide_tmp_t, &c.wide_t}) drop(*t);
        for (Tex& t : c.masks) drop(t);
        glDeleteFramebuffers(1, &c.fbo);
        glDeleteRenderbuffers(1, &c.depth);
        held.reset();
    }
}

}  // namespace makeup
