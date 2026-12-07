#include "render_scene.h"
#include "core.h"
#include "core_v2.h"
#include "core_v3.h"
#include "core_v4.h"
#include "resolve.h"
#include "swml_v4.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {
using GLenum = unsigned int;
using GLuint = unsigned int;
using GLint = int;
using GLboolean = unsigned char;
using GLsizei = int;
constexpr GLenum GL_VIEWPORT = 0x0BA2, GL_DEPTH_TEST = 0x0B71, GL_BLEND = 0x0BE2, GL_CULL_FACE = 0x0B44,
                 GL_SCISSOR_TEST = 0x0C11, GL_STENCIL_TEST = 0x0B90, GL_FRAMEBUFFER_SRGB = 0x8DB9,
                 GL_DEPTH_WRITEMASK = 0x0B72, GL_COLOR_WRITEMASK = 0x0C23, GL_CURRENT_PROGRAM = 0x8B8D,
                 GL_VERTEX_ARRAY_BINDING = 0x85B5, GL_ARRAY_BUFFER_BINDING = 0x8894,
                 GL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6, GL_READ_FRAMEBUFFER_BINDING = 0x8CAA,
                 GL_DRAW_FRAMEBUFFER = 0x8CA9, GL_READ_FRAMEBUFFER = 0x8CA8, GL_ARRAY_BUFFER = 0x8892,
                 GL_ACTIVE_TEXTURE = 0x84E0, GL_TEXTURE0 = 0x84C0, GL_TEXTURE_2D = 0x0DE1,
                 GL_TEXTURE_BINDING_2D = 0x8069, GL_SAMPLER_BINDING = 0x8919, GL_PIXEL_PACK_BUFFER = 0x88EB,
                 GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED, GL_PIXEL_UNPACK_BUFFER = 0x88EC,
                 GL_PIXEL_UNPACK_BUFFER_BINDING = 0x88EF, GL_BLEND_SRC_RGB = 0x80C9, GL_BLEND_DST_RGB = 0x80C8,
                 GL_BLEND_SRC_ALPHA = 0x80CB, GL_BLEND_DST_ALPHA = 0x80CA, GL_BLEND_EQUATION_RGB = 0x8009,
                 GL_BLEND_EQUATION_ALPHA = 0x883D, GL_DRAW_BUFFER = 0x0C01, GL_READ_BUFFER = 0x0C02;
constexpr int kUnits = 8;

#define GLFN(ret, name, ...) using name##_t = ret(WINAPI*)(__VA_ARGS__); name##_t p##name = nullptr;
GLFN(void, glGetIntegerv, GLenum, GLint*)
GLFN(GLboolean, glIsEnabled, GLenum)
GLFN(void, glEnable, GLenum)
GLFN(void, glDisable, GLenum)
GLFN(void, glViewport, GLint, GLint, GLsizei, GLsizei)
GLFN(void, glDepthMask, GLboolean)
GLFN(void, glColorMask, GLboolean, GLboolean, GLboolean, GLboolean)
GLFN(void, glBlendFuncSeparate, GLenum, GLenum, GLenum, GLenum)
GLFN(void, glBlendEquationSeparate, GLenum, GLenum)
GLFN(void, glUseProgram, GLuint)
GLFN(void, glBindVertexArray, GLuint)
GLFN(void, glBindBuffer, GLenum, GLuint)
GLFN(void, glBindFramebuffer, GLenum, GLuint)
GLFN(void, glActiveTexture, GLenum)
GLFN(void, glBindTexture, GLenum, GLuint)
GLFN(void, glBindSampler, GLuint, GLuint)
GLFN(void, glDrawBuffer, GLenum)
GLFN(void, glReadBuffer, GLenum)
#undef GLFN

void* gl_proc(const char* name)
{
    using Get = PROC(WINAPI*)(LPCSTR);
    static HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    static auto get = gl ? reinterpret_cast<Get>(GetProcAddress(gl, "wglGetProcAddress")) : nullptr;
    void* p = get ? reinterpret_cast<void*>(get(name)) : nullptr;
    const auto v = reinterpret_cast<intptr_t>(p);
    if (v >= -1 && v <= 3) p = gl ? reinterpret_cast<void*>(GetProcAddress(gl, name)) : nullptr;
    return p;
}

constexpr char kTonemapDraw[] =
    "48 89 5C 24 18 48 89 6C 24 20 41 55 41 56 41 57 48 83 EC 30 48 8B E9 4D 8B F1 33 C9 49 8B D8 4C 8B EA "
    "E8 ?? ?? ?? ?? 8B C8 FF 15 ?? ?? ?? ?? 8B 53 48 B9 E1 0D 00 00 FF 15";
constexpr char kScenePlanes[] = "C7 85 ?? ?? 00 00 00 08 9D 46 0F 10 8D ?? ?? 00 00 F2 41 0F 10 57 10 F3 0F 10 35 ?? ?? ?? ??";
constexpr char kCameraNear[] = "C7 81 6C 02 00 00 CD CC CC 3D";
constexpr size_t kSetA = 0x08, kSetB = 0x18, kRtFramebuffer = 0x28, kRtWidth = 0x2c, kRtHeight = 0x30,
                 kRtColor = 0x48, kRtDepth = 0x50, kSetFromBloom = 0x48;

using Draw_t = void(__fastcall*)(void*, void*, void*, void*);
Draw_t g_original = nullptr;
float g_near = 0, g_far = 0, g_log_c = 0;

// The scene's depth is logarithmic: every scene shader includes rom/graphics/shaders/depth_utils.glslh and writes
// gl_FragDepth = log(w*C + 1) / log(far*C + 1) (the log's base cancels out). Its constants are read from that file;
// the event stays off unless they parse, the mapping reads as above and near/far agree with the game's code.
bool read_depth_constants(float near_code, float far_code, float& c_out)
{
    wchar_t path[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    if (!n || n >= MAX_PATH * 2) return false;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return false;
    *slash = 0;
    if (wcscat_s(path, L"\\rom\\graphics\\shaders\\depth_utils.glslh")) return false;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        corelog("scene render event unavailable: can't read the game's depth shader (rom\\graphics\\shaders\\depth_utils.glslh)");
        return false;
    }
    char text[16384]{};
    DWORD got = 0;
    const BOOL ok = ReadFile(f, text, sizeof text - 1, &got, nullptr);
    CloseHandle(f);
    if (!ok || !got) return false;
    auto constant = [&](const char* name, float& out) {
        const char* p = strstr(text, name);
        if (!p) return false;
        char* end = nullptr;
        out = strtof(p + strlen(name), &end);
        return end != p + strlen(name) && std::isfinite(out);
    };
    float near_file = 0, far_file = 0, c = 0;
    const bool parsed = constant("const float near = ", near_file) && constant("const float far = ", far_file) &&
                        constant("const float C = ", c) && strstr(text, "(far*C + 1.0)") && strstr(text, "pos.w*C + 1.0") &&
                        strstr(text, "float log_z_to_frag_depth(");
    if (!parsed || !(c > 0) || fabsf(far_file - far_code) > 0.5f || fabsf(near_file - near_code) > 1e-4f) {
        corelog("scene render event unavailable: the game's depth shader changed (near %g far %g C %g; code near %g far %g)",
                near_file, far_file, c, near_code, far_code);
        return false;
    }
    c_out = c;
    return true;
}
std::atomic<bool> g_live{false};

struct Target { GLuint framebuffer, color, depth; uint32_t width, height; };
// The scene target and the depth of A; false unless the layout reads back as expected (wrong layout: no event).
bool read_target(void* rt, void* bloom, Target& out)
{
    __try {
        if (!rt || !bloom) return false;
        auto* set = static_cast<uint8_t*>(bloom) - kSetFromBloom;
        void* a = *reinterpret_cast<void**>(set + kSetA);
        void* b = *reinterpret_cast<void**>(set + kSetB);
        if (rt != a && rt != b) return false;
        auto* r = static_cast<uint8_t*>(rt);
        out.framebuffer = *reinterpret_cast<GLuint*>(r + kRtFramebuffer);
        out.width = *reinterpret_cast<uint32_t*>(r + kRtWidth);
        out.height = *reinterpret_cast<uint32_t*>(r + kRtHeight);
        out.color = *reinterpret_cast<GLuint*>(r + kRtColor);
        out.depth = *reinterpret_cast<GLuint*>(static_cast<uint8_t*>(a) + kRtDepth);
        const auto* ra = static_cast<uint8_t*>(a);
        if (*reinterpret_cast<const uint32_t*>(ra + kRtWidth) != out.width ||
            *reinterpret_cast<const uint32_t*>(ra + kRtHeight) != out.height) return false;
        // The window (0) or the main view's B (FXAA after tonemap); a vehicle camera screen binds its own output.
        const GLuint b_framebuffer = *reinterpret_cast<GLuint*>(static_cast<uint8_t*>(b) + kRtFramebuffer);
        GLint bound = -1;
        pglGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound);
        if (bound != 0 && GLuint(bound) != b_framebuffer) return false;
        return out.framebuffer && out.color && out.depth && out.width && out.height && out.width < 32768 && out.height < 32768;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct Saved {
    GLint program, vao, array_buffer, draw_fb, read_fb, viewport[4], active, textures[kUnits], samplers[kUnits];
    GLint pack, unpack, depth_mask, color_mask[4], src_rgb, dst_rgb, src_a, dst_a, eq_rgb, eq_a, draw_buffer, read_buffer;
    GLboolean depth, blend, cull, scissor, stencil, srgb;
};
void save(Saved& s)
{
    pglGetIntegerv(GL_CURRENT_PROGRAM, &s.program);
    pglGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s.vao);
    pglGetIntegerv(GL_ARRAY_BUFFER_BINDING, &s.array_buffer);
    pglGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s.draw_fb);
    pglGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &s.read_fb);
    pglGetIntegerv(GL_VIEWPORT, s.viewport);
    pglGetIntegerv(GL_ACTIVE_TEXTURE, &s.active);
    for (int i = 0; i < kUnits; ++i) {
        pglActiveTexture(GL_TEXTURE0 + i);
        pglGetIntegerv(GL_TEXTURE_BINDING_2D, &s.textures[i]);
        pglGetIntegerv(GL_SAMPLER_BINDING, &s.samplers[i]);
    }
    pglGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &s.pack);
    pglGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &s.unpack);
    pglGetIntegerv(GL_DEPTH_WRITEMASK, &s.depth_mask);
    pglGetIntegerv(GL_COLOR_WRITEMASK, s.color_mask);
    pglGetIntegerv(GL_BLEND_SRC_RGB, &s.src_rgb);
    pglGetIntegerv(GL_BLEND_DST_RGB, &s.dst_rgb);
    pglGetIntegerv(GL_BLEND_SRC_ALPHA, &s.src_a);
    pglGetIntegerv(GL_BLEND_DST_ALPHA, &s.dst_a);
    pglGetIntegerv(GL_BLEND_EQUATION_RGB, &s.eq_rgb);
    pglGetIntegerv(GL_BLEND_EQUATION_ALPHA, &s.eq_a);
    pglGetIntegerv(GL_DRAW_BUFFER, &s.draw_buffer);
    pglGetIntegerv(GL_READ_BUFFER, &s.read_buffer);
    s.depth = pglIsEnabled(GL_DEPTH_TEST);
    s.blend = pglIsEnabled(GL_BLEND);
    s.cull = pglIsEnabled(GL_CULL_FACE);
    s.scissor = pglIsEnabled(GL_SCISSOR_TEST);
    s.stencil = pglIsEnabled(GL_STENCIL_TEST);
    s.srgb = pglIsEnabled(GL_FRAMEBUFFER_SRGB);
}
void set_flag(GLenum cap, GLboolean on) { if (on) pglEnable(cap); else pglDisable(cap); }
void restore(const Saved& s)
{
    pglBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(s.read_fb));
    pglBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(s.draw_fb));
    pglDrawBuffer(GLenum(s.draw_buffer));
    pglReadBuffer(GLenum(s.read_buffer));
    pglViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    pglUseProgram(GLuint(s.program));
    pglBindVertexArray(GLuint(s.vao));
    pglBindBuffer(GL_ARRAY_BUFFER, GLuint(s.array_buffer));
    pglBindBuffer(GL_PIXEL_PACK_BUFFER, GLuint(s.pack));
    pglBindBuffer(GL_PIXEL_UNPACK_BUFFER, GLuint(s.unpack));
    for (int i = 0; i < kUnits; ++i) {
        pglActiveTexture(GL_TEXTURE0 + i);
        pglBindTexture(GL_TEXTURE_2D, GLuint(s.textures[i]));
        pglBindSampler(GLuint(i), GLuint(s.samplers[i]));
    }
    pglActiveTexture(GLenum(s.active));
    pglDepthMask(GLboolean(s.depth_mask));
    pglColorMask(GLboolean(s.color_mask[0]), GLboolean(s.color_mask[1]), GLboolean(s.color_mask[2]), GLboolean(s.color_mask[3]));
    pglBlendFuncSeparate(GLenum(s.src_rgb), GLenum(s.dst_rgb), GLenum(s.src_a), GLenum(s.dst_a));
    pglBlendEquationSeparate(GLenum(s.eq_rgb), GLenum(s.eq_a));
    set_flag(GL_DEPTH_TEST, s.depth);
    set_flag(GL_BLEND, s.blend);
    set_flag(GL_CULL_FACE, s.cull);
    set_flag(GL_SCISSOR_TEST, s.scissor);
    set_flag(GL_STENCIL_TEST, s.stencil);
    set_flag(GL_FRAMEBUFFER_SRGB, s.srgb);
}

int g_gl = 0; // render thread only: 0 not loaded yet, 1 loaded, -1 missing (event off)
bool load_gl()
{
#define LOAD(name) p##name = reinterpret_cast<name##_t>(gl_proc(#name)); if (!p##name) { corelog("scene render event off: no GL %s", #name); return false; }
    LOAD(glGetIntegerv) LOAD(glIsEnabled) LOAD(glEnable) LOAD(glDisable) LOAD(glViewport)
    LOAD(glDepthMask) LOAD(glColorMask) LOAD(glBlendFuncSeparate) LOAD(glBlendEquationSeparate) LOAD(glUseProgram)
    LOAD(glBindVertexArray) LOAD(glBindBuffer) LOAD(glBindFramebuffer) LOAD(glActiveTexture) LOAD(glBindTexture)
    LOAD(glBindSampler) LOAD(glDrawBuffer) LOAD(glReadBuffer)
#undef LOAD
    corelog("scene render event: GL functions loaded");
    return true;
}

void __fastcall draw_detour(void* material, void* mesh, void* rt, void* bloom)
{
    if (g_live.load(std::memory_order_relaxed) && core_v2_has_listeners("swml.render.scene")) {
        if (!g_gl) g_gl = load_gl() ? 1 : -1;
        if (g_gl < 0) {
            g_original(material, mesh, rt, bloom);
            return;
        }
        Target t{};
        if (read_target(rt, bloom, t)) {
            swml_render_scene scene{sizeof(scene), t.width, t.height, t.color, t.framebuffer, t.depth, g_near, g_far, g_log_c};
            Saved s{};
            save(s);
            core_v2_dispatch(SWML_LANE_RENDER, "swml.render.scene", &scene, sizeof(scene));
            restore(s);
        } // else a vehicle camera screen, the tile editor's own renderer, or a changed layout: no event
    }
    g_original(material, mesh, rt, bloom);
}
} // namespace

bool core_render_scene_install()
{
    if (core_dedicated_server()) return false; // HookSide::client: a server draws nothing
    const uintptr_t draw = native_find_pattern(kTonemapDraw);
    const uintptr_t planes = native_find_pattern(kScenePlanes);
    const uintptr_t camera = native_find_pattern(kCameraNear);
    if (!draw || !planes || !camera) {
        corelog("scene render event unavailable: the game's tonemap draw or scene camera changed (%d%d%d)", !!draw, !!planes, !!camera);
        return false;
    }
    float scale = 0;
    const uintptr_t load_end = planes + sizeof(kScenePlanes) / 3; // the pattern is "XX " per byte
    std::memcpy(&scale, reinterpret_cast<const void*>(load_end + *reinterpret_cast<const int32_t*>(load_end - 4)), 4);
    if (!(scale > 0.01f && scale <= 1.0f)) {
        corelog("scene render event unavailable: unexpected near-plane scale %g", scale);
        return false;
    }
    g_near = 0.1f * scale;
    g_far = 20100.0f;
    if (!read_depth_constants(g_near, g_far, g_log_c)) return false;
    if (!GetModuleHandleW(L"opengl32.dll")) {
        corelog("scene render event unavailable: opengl32.dll not loaded");
        return false;
    }
    if (!core_internal_hook(reinterpret_cast<void*>(draw), reinterpret_cast<void*>(&draw_detour),
                            reinterpret_cast<void**>(&g_original), "SDK scene render event")) return false;
    g_live.store(true);
    core_v4_add_capabilities(SWML_V4_CAP_RENDER_SCENE);
    corelog("scene render event: on (near %.3f, far %.0f, log depth C %g)", g_near, g_far, g_log_c);
    return true;
}
