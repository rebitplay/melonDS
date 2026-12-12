// See rebit_gl.h.
#include "rebit_gl.h"

#include <cstdlib>

#include <vector>

#include <emscripten.h>

EM_JS(void, rebit_gl_color_maski, (unsigned index, int r, int g, int b, int a), {
    const context = GL.currentContext;
    const gl = context && context.GLctx;
    if (!gl) return;
    if (context.rebitDrawBuffersIndexed === undefined)
        context.rebitDrawBuffersIndexed = gl.getExtension("OES_draw_buffers_indexed") || null;
    const ext = context.rebitDrawBuffersIndexed;
    if (ext) ext.colorMaskiOES(index, !!r, !!g, !!b, !!a);
    else if (index === 0) gl.colorMask(!!r, !!g, !!b, !!a);
});

EM_JS(int, rebit_gl_has_draw_buffers_indexed, (), {
    const context = GL.currentContext;
    const gl = context && context.GLctx;
    return gl && gl.getExtension("OES_draw_buffers_indexed") ? 1 : 0;
});

bool rebitHasDrawBuffersIndexed()
{
    return rebit_gl_has_draw_buffers_indexed() != 0;
}

namespace
{
bool SplitTargets = false;
}

void rebitSetSplitTargets(bool split)
{
    SplitTargets = split;
}

bool rebitSplitTargets()
{
    return SplitTargets;
}

void rebitColorMaski(GLuint buf, GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    if (SplitTargets && buf != 0)
        return;
    const GLint mask = (r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
#ifndef REBIT_GL_NO_CACHE
    if (buf < 4)
    {
        if (rebitGl.ColorMask[buf] == mask)
            return;
        rebitGl.ColorMask[buf] = mask;
    }
#endif
    if (!SplitTargets)
        rebit_gl_color_maski(buf, r, g, b, a);
    else
        glColorMask(r, g, b, a);
}

namespace
{
std::vector<uint16_t> Scratch;

// A1 B5 G5 R5 -> R5 G5 B5 A1
const uint16_t* To5551(const void* data, size_t count)
{
    if (!data)
        return nullptr;
    Scratch.resize(count);
    const uint16_t* in = static_cast<const uint16_t*>(data);
    for (size_t i = 0; i < count; i++)
    {
        const uint16_t c = in[i];
        Scratch[i] = ((c & 0x1F) << 11) | (((c >> 5) & 0x1F) << 6) | (((c >> 10) & 0x1F) << 1) | (c >> 15);
    }
    return Scratch.data();
}
}

void rebitTexImage2D1555(GLenum target, GLint level, GLsizei width, GLsizei height, const void* data)
{
    glTexImage2D(target, level, GL_RGB5_A1, width, height, 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1,
        To5551(data, (size_t)width * height));
}

void rebitTexSubImage2D1555(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, const void* data)
{
    glTexSubImage2D(target, level, x, y, width, height, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1,
        To5551(data, (size_t)width * height));
}

void rebitTexImage3D1555(GLenum target, GLint level, GLsizei width, GLsizei height, GLsizei depth, const void* data)
{
    glTexImage3D(target, level, GL_RGB5_A1, width, height, depth, 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1,
        To5551(data, (size_t)width * height * depth));
}

void rebitTexSubImage3D1555(GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei width, GLsizei height,
    GLsizei depth, const void* data)
{
    glTexSubImage3D(target, level, x, y, z, width, height, depth, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1,
        To5551(data, (size_t)width * height * depth));
}

void rebitReadPixels1555(GLint x, GLint y, GLsizei width, GLsizei height, void* data)
{
    static std::vector<uint8_t> rgba;
    rgba.resize((size_t)width * height * 4);
    glReadPixels(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    uint16_t* out = static_cast<uint16_t*>(data);
    for (size_t i = 0; i < (size_t)width * height; i++)
    {
        const uint8_t* p = &rgba[i * 4];
        out[i] = (p[0] >> 3) | ((p[1] >> 3) << 5) | ((p[2] >> 3) << 10) | ((p[3] >= 128) << 15);
    }
}

#ifndef REBIT_GL_NO_CACHE
RebitGlCache rebitGl {};

void rebitGlCacheReset()
{
    rebitGl.ActiveUnit = -1;
    for (auto& unit : rebitGl.Textures)
        unit[0] = unit[1] = RebitGlCache::Unknown;
    for (GLuint i = 0; i < rebitGl.ParamsLength; i++)
        rebitGl.Params[i] = {-1, -1, -1, -1};
    rebitGl.StencilFunc[0] = rebitGl.StencilOp[0] = -1;
    rebitGl.StencilMask = rebitGl.DepthFunc = rebitGl.DepthMask = -1;
    for (GLint& mask : rebitGl.ColorMask)
        mask = -1;
    for (GLint& enabled : rebitGl.Enabled)
        enabled = -1;
    rebitGl.Program = rebitGl.VertexArray = RebitGlCache::Unknown;
    rebitGl.DrawFramebuffer = rebitGl.ReadFramebuffer = rebitGl.ArrayBuffer = RebitGlCache::Unknown;
}

RebitGlTexParams* rebitGlTexParams(GLuint texture)
{
    if (texture >= rebitGl.ParamsLength)
    {
        if (texture >= 1u << 20)
            return nullptr;
        GLuint length = rebitGl.ParamsLength ? rebitGl.ParamsLength : 256;
        while (length <= texture)
            length *= 2;
        auto* grown = static_cast<RebitGlTexParams*>(realloc(rebitGl.Params, length * sizeof(RebitGlTexParams)));
        if (!grown)
            return nullptr;
        for (GLuint i = rebitGl.ParamsLength; i < length; i++)
            grown[i] = {-1, -1, -1, -1};
        rebitGl.Params = grown;
        rebitGl.ParamsLength = length;
    }
    return &rebitGl.Params[texture];
}

void rebitGlGenTextures(GLsizei n, GLuint* textures)
{
    (glGenTextures)(n, textures);
    for (GLsizei i = 0; i < n; i++)
        if (textures[i] < rebitGl.ParamsLength)
            rebitGl.Params[textures[i]] = {-1, -1, -1, -1};
}

void rebitGlDeleteTextures(GLsizei n, const GLuint* textures)
{
    for (GLsizei i = 0; i < n; i++)
    {
        if (textures[i] < rebitGl.ParamsLength)
            rebitGl.Params[textures[i]] = {-1, -1, -1, -1};
        // GL unbinds a deleted texture from every unit
        for (auto& unit : rebitGl.Textures)
            for (GLuint& bound : unit)
                if (bound == textures[i])
                    bound = 0;
    }
    (glDeleteTextures)(n, textures);
}
#endif
