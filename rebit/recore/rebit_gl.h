// melonDS's OpenGL renderer on WebGL2 (OpenGL ES 3.0 through Emscripten): the GL header the
// renderer includes (MELONDS_GL_HEADER), with the few desktop entry points it uses mapped onto
// ES 3.0 and WebGL2 extensions. Texture uploads and readbacks in the DS's own 16-bit format
// (GL_UNSIGNED_SHORT_1_5_5_5_REV, which ES lacks) go through rebitGL helpers at their call sites.
#ifndef REBIT_GL_H
#define REBIT_GL_H

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <cstddef>
#include <cstdint>

// Per-draw-buffer colour masks: OES_draw_buffers_indexed. Chromium has that extension only with its
// passthrough command decoder, which Android's WebView does not use, so there the renderer runs with
// split targets (rebitSplitTargets): what it masks apart in one attachment lives in attachments of
// their own, picked per pass with glDrawBuffers. Buffer 0's mask (all or nothing in this renderer)
// is then the context's colour mask and the other buffers' masks do nothing here.
void rebitColorMaski(GLuint buf, GLboolean r, GLboolean g, GLboolean b, GLboolean a);
#define glColorMaski rebitColorMaski
bool rebitHasDrawBuffersIndexed();
void rebitSetSplitTargets(bool split);
bool rebitSplitTargets();

static inline void rebitDrawBuffer(GLenum buffer)
{
    glDrawBuffers(1, &buffer);
}
#define glDrawBuffer rebitDrawBuffer

// every texture the renderer attaches this way is a 2D texture
#define glFramebufferTexture(target, attachment, texture, level) \
    glFramebufferTexture2D(target, attachment, GL_TEXTURE_2D, texture, level)

#define glClearDepth glClearDepthf
#define glDepthRange glDepthRangef

// WebGL2 has no border clamping; the shaders that need a transparent outside test the
// coordinates themselves (REBIT_NO_BORDER_CLAMP)
#define GL_CLAMP_TO_BORDER GL_CLAMP_TO_EDGE

// fragment outputs get layout(location) in the shader source instead (OpenGLSupport.cpp)
#define glBindFragDataLocation(program, index, name) ((void)0)

// The DS's 16-bit colours (A1 B5 G5 R5, GL's 1_5_5_5_REV) as ES's RGB5_A1 (R5 G5 B5 A1)
// uploads, and back from an RGBA8 readback.
void rebitTexImage2D1555(GLenum target, GLint level, GLsizei width, GLsizei height, const void* data);
void rebitTexSubImage2D1555(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, const void* data);
void rebitTexImage3D1555(GLenum target, GLint level, GLsizei width, GLsizei height, GLsizei depth, const void* data);
void rebitTexSubImage3D1555(GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei width, GLsizei height,
    GLsizei depth, const void* data);
void rebitReadPixels1555(GLint x, GLint y, GLsizei width, GLsizei height, void* data);


// A cache of the GL state the renderer sets before each polygon batch (texture bindings and wrap
// modes, stencil and depth state, enables): about 3,500 WebGL calls a frame in Mario Kart DS
// otherwise, most of them repeating state already set, and each a wasm -> JS -> WebGL call that
// costs far more on a phone than on a desktop. A call goes to GL only when it changes something.
// rebitGlCacheReset() forgets everything (each frame and on a context reset), so whatever else
// uses the shared context between frames can never leave the cache stale.
#ifndef REBIT_GL_NO_CACHE
struct RebitGlTexParams
{
    GLint WrapS, WrapT, MinFilter, MagFilter; // -1: not known
};

struct RebitGlCache
{
    static constexpr int Units = 16;
    static constexpr GLuint Unknown = 0xFFFFFFFFu;
    GLint ActiveUnit;                 // -1: not known
    GLuint Textures[Units][2];        // GL_TEXTURE_2D, GL_TEXTURE_2D_ARRAY
    RebitGlTexParams* Params;         // by texture name
    GLuint ParamsLength;
    GLint StencilFunc[3], StencilOp[3], StencilMask, DepthFunc, DepthMask;
    GLint ColorMask[4];               // per draw buffer (0..3), as bits r g b a; -1: not known
    GLint Enabled[8];                 // the capabilities below; -1: not known
    GLuint Program, VertexArray, DrawFramebuffer, ReadFramebuffer, ArrayBuffer;
};
extern RebitGlCache rebitGl;
void rebitGlCacheReset();
RebitGlTexParams* rebitGlTexParams(GLuint texture);
void rebitGlGenTextures(GLsizei n, GLuint* textures);
void rebitGlDeleteTextures(GLsizei n, const GLuint* textures);

static inline int rebitGlTarget(GLenum target)
{
    return target == GL_TEXTURE_2D ? 0 : target == GL_TEXTURE_2D_ARRAY ? 1 : -1;
}

static inline void rebitGlActiveTexture(GLenum unit)
{
    if (rebitGl.ActiveUnit == (GLint)unit)
        return;
    rebitGl.ActiveUnit = (GLint)unit;
    (glActiveTexture)(unit);
}

static inline void rebitGlBindTexture(GLenum target, GLuint texture)
{
    const int t = rebitGlTarget(target);
    const int unit = rebitGl.ActiveUnit - (GLint)GL_TEXTURE0;
    if (t >= 0 && unit >= 0 && unit < RebitGlCache::Units)
    {
        if (rebitGl.Textures[unit][t] == texture)
            return;
        rebitGl.Textures[unit][t] = texture;
    }
    (glBindTexture)(target, texture);
}

static inline void rebitGlTexParameteri(GLenum target, GLenum pname, GLint param)
{
    const int t = rebitGlTarget(target);
    const int unit = rebitGl.ActiveUnit - (GLint)GL_TEXTURE0;
    GLint* slot = nullptr;
    // no texture bound (an untextured polygon): WebGL answers INVALID_OPERATION, and there is nothing to set
    if (t >= 0 && unit >= 0 && unit < RebitGlCache::Units && rebitGl.Textures[unit][t] == 0)
        return;
    if (t >= 0 && unit >= 0 && unit < RebitGlCache::Units && rebitGl.Textures[unit][t] != RebitGlCache::Unknown)
    {
        RebitGlTexParams* params = rebitGlTexParams(rebitGl.Textures[unit][t]);
        if (params)
            slot = pname == GL_TEXTURE_WRAP_S ? &params->WrapS : pname == GL_TEXTURE_WRAP_T ? &params->WrapT
                : pname == GL_TEXTURE_MIN_FILTER ? &params->MinFilter : pname == GL_TEXTURE_MAG_FILTER ? &params->MagFilter
                : nullptr;
    }
    if (slot && *slot == param)
        return;
    if (slot)
        *slot = param;
    (glTexParameteri)(target, pname, param);
}

static inline void rebitGlStencilFunc(GLenum func, GLint ref, GLuint mask)
{
    if (rebitGl.StencilFunc[0] == (GLint)func && rebitGl.StencilFunc[1] == ref && rebitGl.StencilFunc[2] == (GLint)mask)
        return;
    rebitGl.StencilFunc[0] = (GLint)func;
    rebitGl.StencilFunc[1] = ref;
    rebitGl.StencilFunc[2] = (GLint)mask;
    (glStencilFunc)(func, ref, mask);
}

static inline void rebitGlStencilOp(GLenum fail, GLenum zfail, GLenum zpass)
{
    if (rebitGl.StencilOp[0] == (GLint)fail && rebitGl.StencilOp[1] == (GLint)zfail && rebitGl.StencilOp[2] == (GLint)zpass)
        return;
    rebitGl.StencilOp[0] = (GLint)fail;
    rebitGl.StencilOp[1] = (GLint)zfail;
    rebitGl.StencilOp[2] = (GLint)zpass;
    (glStencilOp)(fail, zfail, zpass);
}

static inline void rebitGlStencilMask(GLuint mask)
{
    if (rebitGl.StencilMask == (GLint)mask)
        return;
    rebitGl.StencilMask = (GLint)mask;
    (glStencilMask)(mask);
}

static inline void rebitGlDepthFunc(GLenum func)
{
    if (rebitGl.DepthFunc == (GLint)func)
        return;
    rebitGl.DepthFunc = (GLint)func;
    (glDepthFunc)(func);
}

static inline void rebitGlDepthMask(GLboolean flag)
{
    if (rebitGl.DepthMask == (GLint)flag)
        return;
    rebitGl.DepthMask = (GLint)flag;
    (glDepthMask)(flag);
}

static inline int rebitGlCapability(GLenum cap)
{
    switch (cap)
    {
    case GL_DEPTH_TEST: return 0;
    case GL_STENCIL_TEST: return 1;
    case GL_BLEND: return 2;
    case GL_CULL_FACE: return 3;
    case GL_SCISSOR_TEST: return 4;
    case GL_POLYGON_OFFSET_FILL: return 5;
    case GL_DITHER: return 6;
    default: return -1;
    }
}

static inline void rebitGlEnable(GLenum cap)
{
    const int i = rebitGlCapability(cap);
    if (i >= 0)
    {
        if (rebitGl.Enabled[i] == 1)
            return;
        rebitGl.Enabled[i] = 1;
    }
    (glEnable)(cap);
}

static inline void rebitGlDisable(GLenum cap)
{
    const int i = rebitGlCapability(cap);
    if (i >= 0)
    {
        if (rebitGl.Enabled[i] == 0)
            return;
        rebitGl.Enabled[i] = 0;
    }
    (glDisable)(cap);
}

static inline void rebitGlUseProgram(GLuint program)
{
    if (rebitGl.Program == program)
        return;
    rebitGl.Program = program;
    (glUseProgram)(program);
}

static inline void rebitGlBindVertexArray(GLuint array)
{
    if (rebitGl.VertexArray == array)
        return;
    rebitGl.VertexArray = array;
    (glBindVertexArray)(array);
}

static inline void rebitGlBindFramebuffer(GLenum target, GLuint framebuffer)
{
    const bool draw = target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER;
    const bool read = target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER;
    if ((!draw || rebitGl.DrawFramebuffer == framebuffer) && (!read || rebitGl.ReadFramebuffer == framebuffer))
        return;
    if (draw)
        rebitGl.DrawFramebuffer = framebuffer;
    if (read)
        rebitGl.ReadFramebuffer = framebuffer;
    (glBindFramebuffer)(target, framebuffer);
}

static inline void rebitGlBindBuffer(GLenum target, GLuint buffer)
{
    // only GL_ARRAY_BUFFER is context state; the element array binding belongs to the vertex array
    if (target == GL_ARRAY_BUFFER)
    {
        if (rebitGl.ArrayBuffer == buffer)
            return;
        rebitGl.ArrayBuffer = buffer;
    }
    (glBindBuffer)(target, buffer);
}

#define glActiveTexture(unit) rebitGlActiveTexture(unit)
#define glBindTexture(target, texture) rebitGlBindTexture(target, texture)
#define glTexParameteri(target, pname, param) rebitGlTexParameteri(target, pname, param)
#define glStencilFunc(func, ref, mask) rebitGlStencilFunc(func, ref, mask)
#define glStencilOp(fail, zfail, zpass) rebitGlStencilOp(fail, zfail, zpass)
#define glStencilMask(mask) rebitGlStencilMask(mask)
#define glDepthFunc(func) rebitGlDepthFunc(func)
#define glDepthMask(flag) rebitGlDepthMask(flag)
#define glEnable(cap) rebitGlEnable(cap)
#define glDisable(cap) rebitGlDisable(cap)
#define glUseProgram(program) rebitGlUseProgram(program)
#define glBindVertexArray(array) rebitGlBindVertexArray(array)
#define glBindFramebuffer(target, framebuffer) rebitGlBindFramebuffer(target, framebuffer)
#define glBindBuffer(target, buffer) rebitGlBindBuffer(target, buffer)
#define glGenTextures(n, textures) rebitGlGenTextures(n, textures)
#define glDeleteTextures(n, textures) rebitGlDeleteTextures(n, textures)
#endif

#endif
