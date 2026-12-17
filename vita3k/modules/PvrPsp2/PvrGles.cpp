// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

// Made by switch32/pvr/gen_pvr.py: do not edit. Function names and NIDs from
// PVR_PSP2 (GrapheneCt, https://github.com/GrapheneCt/PVR_PSP2).
// OpenGL ES 1.1 and 2.0 (libGLESv1_CM, libGLESv2): Mesa's own functions.

#include "PvrPsp2.h"

#include <cstdint>

EXPORT(void, glActiveTexture, unsigned int texture) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glActiveTexture"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(texture);
}

EXPORT(void, glAlphaFunc, unsigned int func, float ref) {
    using Fn = void (*)(unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glAlphaFunc"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(func, ref);
}

EXPORT(void, glAlphaFuncx, unsigned int func, int ref) {
    using Fn = void (*)(unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glAlphaFuncx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(func, ref);
}

EXPORT(void, glAttachShader, unsigned int program, unsigned int shader) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glAttachShader"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, shader);
}

EXPORT(void, glBindAttribLocation, unsigned int program, unsigned int index, const char * name) {
    using Fn = void (*)(unsigned int, unsigned int, const char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindAttribLocation"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, index, name);
}

EXPORT(void, glBindBuffer, unsigned int target, unsigned int buffer) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindBuffer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, buffer);
}

EXPORT(void, glBindFramebuffer, unsigned int target, unsigned int framebuffer) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindFramebuffer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, framebuffer);
}

EXPORT(void, glBindFramebufferOES, unsigned int target, unsigned int framebuffer) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindFramebufferOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, framebuffer);
}

EXPORT(void, glBindRenderbuffer, unsigned int target, unsigned int renderbuffer) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindRenderbuffer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, renderbuffer);
}

EXPORT(void, glBindRenderbufferOES, unsigned int target, unsigned int renderbuffer) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindRenderbufferOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, renderbuffer);
}

EXPORT(void, glBindTexture, unsigned int target, unsigned int texture) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindTexture"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, texture);
}

EXPORT(void, glBindVertexArrayOES, unsigned int array) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBindVertexArrayOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(array);
}

EXPORT(void, glBlendColor, float red, float green, float blue, float alpha) {
    using Fn = void (*)(float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendColor"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(red, green, blue, alpha);
}

EXPORT(void, glBlendEquation, unsigned int mode) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendEquation"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode);
}

EXPORT(void, glBlendEquationOES, unsigned int mode) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendEquationOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode);
}

EXPORT(void, glBlendEquationSeparate, unsigned int modeRGB, unsigned int modeAlpha) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendEquationSeparate"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(modeRGB, modeAlpha);
}

EXPORT(void, glBlendEquationSeparateOES, unsigned int modeRGB, unsigned int modeAlpha) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendEquationSeparateOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(modeRGB, modeAlpha);
}

EXPORT(void, glBlendFunc, unsigned int sfactor, unsigned int dfactor) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendFunc"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(sfactor, dfactor);
}

EXPORT(void, glBlendFuncSeparate, unsigned int sfactorRGB, unsigned int dfactorRGB, unsigned int sfactorAlpha, unsigned int dfactorAlpha) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendFuncSeparate"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(sfactorRGB, dfactorRGB, sfactorAlpha, dfactorAlpha);
}

EXPORT(void, glBlendFuncSeparateOES, unsigned int srcRGB, unsigned int dstRGB, unsigned int srcAlpha, unsigned int dstAlpha) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBlendFuncSeparateOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(srcRGB, dstRGB, srcAlpha, dstAlpha);
}

EXPORT(void, glBufferData, unsigned int target, int32_t size, const void * data, unsigned int usage) {
    using Fn = void (*)(unsigned int, intptr_t, const void *, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBufferData"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, static_cast<intptr_t>(size), data, usage);
}

EXPORT(void, glBufferSubData, unsigned int target, int32_t offset, int32_t size, const void * data) {
    using Fn = void (*)(unsigned int, intptr_t, intptr_t, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glBufferSubData"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, static_cast<intptr_t>(offset), static_cast<intptr_t>(size), data);
}

EXPORT(uint32_t, glCheckFramebufferStatus, unsigned int target) {
    using Fn = unsigned int (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCheckFramebufferStatus"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(target));
}

EXPORT(uint32_t, glCheckFramebufferStatusOES, unsigned int target) {
    using Fn = unsigned int (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCheckFramebufferStatusOES"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(target));
}

EXPORT(void, glClear, unsigned int mask) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClear"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mask);
}

EXPORT(void, glClearColor, float red, float green, float blue, float alpha) {
    using Fn = void (*)(float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClearColor"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(red, green, blue, alpha);
}

EXPORT(void, glClearColorx, int red, int green, int blue, int alpha) {
    using Fn = void (*)(int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClearColorx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(red, green, blue, alpha);
}

EXPORT(void, glClearDepthf, float d) {
    using Fn = void (*)(float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClearDepthf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(d);
}

EXPORT(void, glClearDepthx, int depth) {
    using Fn = void (*)(int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClearDepthx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(depth);
}

EXPORT(void, glClearStencil, int s) {
    using Fn = void (*)(int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClearStencil"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(s);
}

EXPORT(void, glClientActiveTexture, unsigned int texture) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClientActiveTexture"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(texture);
}

EXPORT(void, glClipPlanef, unsigned int p, const float * eqn) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClipPlanef"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(p, eqn);
}

EXPORT(void, glClipPlanex, unsigned int plane, const int * equation) {
    using Fn = void (*)(unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glClipPlanex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(plane, equation);
}

EXPORT(void, glColor4f, float red, float green, float blue, float alpha) {
    using Fn = void (*)(float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glColor4f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(red, green, blue, alpha);
}

EXPORT(void, glColor4ub, unsigned char red, unsigned char green, unsigned char blue, unsigned char alpha) {
    using Fn = void (*)(unsigned char, unsigned char, unsigned char, unsigned char);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glColor4ub"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(red, green, blue, alpha);
}

EXPORT(void, glColor4x, int red, int green, int blue, int alpha) {
    using Fn = void (*)(int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glColor4x"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(red, green, blue, alpha);
}

EXPORT(void, glColorMask, unsigned char red, unsigned char green, unsigned char blue, unsigned char alpha) {
    using Fn = void (*)(unsigned char, unsigned char, unsigned char, unsigned char);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glColorMask"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(red, green, blue, alpha);
}

EXPORT(void, glColorPointer, int size, unsigned int type, int stride, const void * pointer) {
    using Fn = void (*)(int, unsigned int, int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glColorPointer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(size, type, stride, pointer);
}

EXPORT(void, glCompileShader, unsigned int shader) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCompileShader"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(shader);
}

EXPORT(void, glCopyTexImage2D, unsigned int target, int level, unsigned int internalformat, int x, int y, int width, int height, int border) {
    using Fn = void (*)(unsigned int, int, unsigned int, int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCopyTexImage2D"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, level, internalformat, x, y, width, height, border);
}

EXPORT(void, glCopyTexSubImage2D, unsigned int target, int level, int xoffset, int yoffset, int x, int y, int width, int height) {
    using Fn = void (*)(unsigned int, int, int, int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCopyTexSubImage2D"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, level, xoffset, yoffset, x, y, width, height);
}

EXPORT(uint32_t, glCreateProgram) {
    using Fn = unsigned int (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCreateProgram"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn());
}

EXPORT(uint32_t, glCreateShader, unsigned int type) {
    using Fn = unsigned int (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCreateShader"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(type));
}

EXPORT(void, glCullFace, unsigned int mode) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glCullFace"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode);
}

EXPORT(void, glDeleteBuffers, int n, const unsigned int * buffers) {
    using Fn = void (*)(int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteBuffers"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, buffers);
}

EXPORT(void, glDeleteFramebuffers, int n, const unsigned int * framebuffers) {
    using Fn = void (*)(int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteFramebuffers"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, framebuffers);
}

EXPORT(void, glDeleteFramebuffersOES, int n, const unsigned int * framebuffers) {
    using Fn = void (*)(int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteFramebuffersOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, framebuffers);
}

EXPORT(void, glDeleteProgram, unsigned int program) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteProgram"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program);
}

EXPORT(void, glDeleteRenderbuffers, int n, const unsigned int * renderbuffers) {
    using Fn = void (*)(int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteRenderbuffers"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, renderbuffers);
}

EXPORT(void, glDeleteRenderbuffersOES, int n, const unsigned int * renderbuffers) {
    using Fn = void (*)(int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteRenderbuffersOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, renderbuffers);
}

EXPORT(void, glDeleteShader, unsigned int shader) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteShader"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(shader);
}

EXPORT(void, glDeleteTextures, int n, const unsigned int * textures) {
    using Fn = void (*)(int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteTextures"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, textures);
}

EXPORT(void, glDeleteVertexArraysOES, int n, const unsigned int * arrays) {
    using Fn = void (*)(int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDeleteVertexArraysOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, arrays);
}

EXPORT(void, glDepthFunc, unsigned int func) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDepthFunc"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(func);
}

EXPORT(void, glDepthMask, unsigned char flag) {
    using Fn = void (*)(unsigned char);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDepthMask"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(flag);
}

EXPORT(void, glDepthRangef, float n, float f) {
    using Fn = void (*)(float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDepthRangef"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, f);
}

EXPORT(void, glDepthRangex, int n, int f) {
    using Fn = void (*)(int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDepthRangex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, f);
}

EXPORT(void, glDetachShader, unsigned int program, unsigned int shader) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDetachShader"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, shader);
}

EXPORT(void, glDisable, unsigned int cap) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDisable"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(cap);
}

EXPORT(void, glDisableClientState, unsigned int array) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDisableClientState"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(array);
}

EXPORT(void, glDisableVertexAttribArray, unsigned int index) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDisableVertexAttribArray"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index);
}

EXPORT(void, glDiscardFramebufferEXT, unsigned int target, int numAttachments, const unsigned int * attachments) {
    using Fn = void (*)(unsigned int, int, const unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDiscardFramebufferEXT"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, numAttachments, attachments);
}

EXPORT(void, glDrawArrays, unsigned int mode, int first, int count) {
    using Fn = void (*)(unsigned int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawArrays"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode, first, count);
}

EXPORT(void, glDrawElements, unsigned int mode, int count, unsigned int type, const void * indices) {
    using Fn = void (*)(unsigned int, int, unsigned int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawElements"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode, count, type, indices);
}

EXPORT(void, glDrawTexfOES, float x, float y, float z, float width, float height) {
    using Fn = void (*)(float, float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexfOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z, width, height);
}

EXPORT(void, glDrawTexfvOES, const float * coords) {
    using Fn = void (*)(const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexfvOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coords);
}

EXPORT(void, glDrawTexiOES, int x, int y, int z, int width, int height) {
    using Fn = void (*)(int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexiOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z, width, height);
}

EXPORT(void, glDrawTexivOES, const int * coords) {
    using Fn = void (*)(const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexivOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coords);
}

EXPORT(void, glDrawTexsOES, short x, short y, short z, short width, short height) {
    using Fn = void (*)(short, short, short, short, short);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexsOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z, width, height);
}

EXPORT(void, glDrawTexsvOES, const short * coords) {
    using Fn = void (*)(const short *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexsvOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coords);
}

EXPORT(void, glDrawTexxOES, int x, int y, int z, int width, int height) {
    using Fn = void (*)(int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexxOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z, width, height);
}

EXPORT(void, glDrawTexxvOES, const int * coords) {
    using Fn = void (*)(const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glDrawTexxvOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coords);
}

EXPORT(void, glEGLImageTargetRenderbufferStorageOES, unsigned int target, void * image) {
    using Fn = void (*)(unsigned int, void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glEGLImageTargetRenderbufferStorageOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, image);
}

EXPORT(void, glEGLImageTargetTexture2DOES, unsigned int target, void * image) {
    using Fn = void (*)(unsigned int, void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glEGLImageTargetTexture2DOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, image);
}

EXPORT(void, glEnable, unsigned int cap) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glEnable"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(cap);
}

EXPORT(void, glEnableClientState, unsigned int array) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glEnableClientState"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(array);
}

EXPORT(void, glEnableVertexAttribArray, unsigned int index) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glEnableVertexAttribArray"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index);
}

EXPORT(void, glFinish) {
    using Fn = void (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFinish"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn();
}

EXPORT(void, glFlush) {
    using Fn = void (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFlush"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn();
}

EXPORT(void, glFogf, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFogf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glFogfv, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFogfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, params);
}

EXPORT(void, glFogx, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFogx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glFogxv, unsigned int pname, const int * param) {
    using Fn = void (*)(unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFogxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glFramebufferRenderbuffer, unsigned int target, unsigned int attachment, unsigned int renderbuffertarget, unsigned int renderbuffer) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFramebufferRenderbuffer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, attachment, renderbuffertarget, renderbuffer);
}

EXPORT(void, glFramebufferRenderbufferOES, unsigned int target, unsigned int attachment, unsigned int renderbuffertarget, unsigned int renderbuffer) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFramebufferRenderbufferOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, attachment, renderbuffertarget, renderbuffer);
}

EXPORT(void, glFramebufferTexture2D, unsigned int target, unsigned int attachment, unsigned int textarget, unsigned int texture, int level) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFramebufferTexture2D"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, attachment, textarget, texture, level);
}

EXPORT(void, glFramebufferTexture2DOES, unsigned int target, unsigned int attachment, unsigned int textarget, unsigned int texture, int level) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFramebufferTexture2DOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, attachment, textarget, texture, level);
}

EXPORT(void, glFrontFace, unsigned int mode) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFrontFace"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode);
}

EXPORT(void, glFrustumf, float l, float r, float b, float t, float n, float f) {
    using Fn = void (*)(float, float, float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFrustumf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(l, r, b, t, n, f);
}

EXPORT(void, glFrustumx, int l, int r, int b, int t, int n, int f) {
    using Fn = void (*)(int, int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glFrustumx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(l, r, b, t, n, f);
}

EXPORT(void, glGenBuffers, int n, unsigned int * buffers) {
    using Fn = void (*)(int, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenBuffers"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, buffers);
}

EXPORT(void, glGenFramebuffers, int n, unsigned int * framebuffers) {
    using Fn = void (*)(int, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenFramebuffers"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, framebuffers);
}

EXPORT(void, glGenFramebuffersOES, int n, unsigned int * framebuffers) {
    using Fn = void (*)(int, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenFramebuffersOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, framebuffers);
}

EXPORT(void, glGenRenderbuffers, int n, unsigned int * renderbuffers) {
    using Fn = void (*)(int, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenRenderbuffers"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, renderbuffers);
}

EXPORT(void, glGenRenderbuffersOES, int n, unsigned int * renderbuffers) {
    using Fn = void (*)(int, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenRenderbuffersOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, renderbuffers);
}

EXPORT(void, glGenTextures, int n, unsigned int * textures) {
    using Fn = void (*)(int, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenTextures"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, textures);
}

EXPORT(void, glGenVertexArraysOES, int n, unsigned int * arrays) {
    using Fn = void (*)(int, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenVertexArraysOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(n, arrays);
}

EXPORT(void, glGenerateMipmap, unsigned int target) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenerateMipmap"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target);
}

EXPORT(void, glGenerateMipmapOES, unsigned int target) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGenerateMipmapOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target);
}

EXPORT(void, glGetActiveAttrib, unsigned int program, unsigned int index, int bufSize, int * length, int * size, unsigned int * type, char * name) {
    using Fn = void (*)(unsigned int, unsigned int, int, int *, int *, unsigned int *, char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetActiveAttrib"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, index, bufSize, length, size, type, name);
}

EXPORT(void, glGetActiveUniform, unsigned int program, unsigned int index, int bufSize, int * length, int * size, unsigned int * type, char * name) {
    using Fn = void (*)(unsigned int, unsigned int, int, int *, int *, unsigned int *, char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetActiveUniform"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, index, bufSize, length, size, type, name);
}

EXPORT(void, glGetAttachedShaders, unsigned int program, int maxCount, int * count, unsigned int * shaders) {
    using Fn = void (*)(unsigned int, int, int *, unsigned int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetAttachedShaders"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, maxCount, count, shaders);
}

EXPORT(int32_t, glGetAttribLocation, unsigned int program, const char * name) {
    using Fn = int (*)(unsigned int, const char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetAttribLocation"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return -1;
    }
    return static_cast<int32_t>(fn(program, name));
}

EXPORT(void, glGetBooleanv, unsigned int pname, unsigned char * data) {
    using Fn = void (*)(unsigned int, unsigned char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetBooleanv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, data);
}

EXPORT(void, glGetBufferParameteriv, unsigned int target, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetBufferParameteriv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetBufferPointervOES, unsigned int target, unsigned int pname, void ** params) {
    using Fn = void (*)(unsigned int, unsigned int, void **);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetBufferPointervOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetClipPlanef, unsigned int plane, float * equation) {
    using Fn = void (*)(unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetClipPlanef"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(plane, equation);
}

EXPORT(void, glGetClipPlanex, unsigned int plane, int * equation) {
    using Fn = void (*)(unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetClipPlanex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(plane, equation);
}

EXPORT(uint32_t, glGetError) {
    using Fn = unsigned int (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetError"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn());
}

EXPORT(void, glGetFixedv, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetFixedv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, params);
}

EXPORT(void, glGetFloatv, unsigned int pname, float * data) {
    using Fn = void (*)(unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetFloatv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, data);
}

EXPORT(void, glGetFramebufferAttachmentParameteriv, unsigned int target, unsigned int attachment, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetFramebufferAttachmentParameteriv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, attachment, pname, params);
}

EXPORT(void, glGetFramebufferAttachmentParameterivOES, unsigned int target, unsigned int attachment, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetFramebufferAttachmentParameterivOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, attachment, pname, params);
}

EXPORT(void, glGetIntegerv, unsigned int pname, int * data) {
    using Fn = void (*)(unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetIntegerv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, data);
}

EXPORT(void, glGetLightfv, unsigned int light, unsigned int pname, float * params) {
    using Fn = void (*)(unsigned int, unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetLightfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(light, pname, params);
}

EXPORT(void, glGetLightxv, unsigned int light, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetLightxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(light, pname, params);
}

EXPORT(void, glGetMaterialfv, unsigned int face, unsigned int pname, float * params) {
    using Fn = void (*)(unsigned int, unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetMaterialfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, pname, params);
}

EXPORT(void, glGetMaterialxv, unsigned int face, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetMaterialxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, pname, params);
}

EXPORT(void, glGetPointerv, unsigned int pname, void ** params) {
    using Fn = void (*)(unsigned int, void **);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetPointerv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, params);
}

EXPORT(void, glGetProgramBinaryOES, unsigned int program, int bufSize, int * length, unsigned int * binaryFormat, void * binary) {
    using Fn = void (*)(unsigned int, int, int *, unsigned int *, void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetProgramBinaryOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, bufSize, length, binaryFormat, binary);
}

EXPORT(void, glGetProgramInfoLog, unsigned int program, int bufSize, int * length, char * infoLog) {
    using Fn = void (*)(unsigned int, int, int *, char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetProgramInfoLog"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, bufSize, length, infoLog);
}

EXPORT(void, glGetProgramiv, unsigned int program, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetProgramiv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, pname, params);
}

EXPORT(void, glGetRenderbufferParameteriv, unsigned int target, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetRenderbufferParameteriv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetRenderbufferParameterivOES, unsigned int target, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetRenderbufferParameterivOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetShaderInfoLog, unsigned int shader, int bufSize, int * length, char * infoLog) {
    using Fn = void (*)(unsigned int, int, int *, char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetShaderInfoLog"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(shader, bufSize, length, infoLog);
}

EXPORT(void, glGetShaderPrecisionFormat, unsigned int shadertype, unsigned int precisiontype, int * range, int * precision) {
    using Fn = void (*)(unsigned int, unsigned int, int *, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetShaderPrecisionFormat"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(shadertype, precisiontype, range, precision);
}

EXPORT(void, glGetShaderSource, unsigned int shader, int bufSize, int * length, char * source) {
    using Fn = void (*)(unsigned int, int, int *, char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetShaderSource"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(shader, bufSize, length, source);
}

EXPORT(void, glGetShaderiv, unsigned int shader, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetShaderiv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(shader, pname, params);
}

EXPORT(Ptr<const void>, glGetString, unsigned int name) {
    using Fn = const unsigned char * (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetString"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return Ptr<const void>();
    }
    return Ptr<const void>(static_cast<Address>(reinterpret_cast<uintptr_t>(fn(name))));
}

EXPORT(void, glGetTexEnvfv, unsigned int target, unsigned int pname, float * params) {
    using Fn = void (*)(unsigned int, unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexEnvfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetTexEnviv, unsigned int target, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexEnviv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetTexEnvxv, unsigned int target, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexEnvxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetTexGenfvOES, unsigned int coord, unsigned int pname, float * params) {
    using Fn = void (*)(unsigned int, unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexGenfvOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, params);
}

EXPORT(void, glGetTexGenivOES, unsigned int coord, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexGenivOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, params);
}

EXPORT(void, glGetTexGenxvOES, unsigned int coord, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexGenxvOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, params);
}

EXPORT(void, glGetTexParameterfv, unsigned int target, unsigned int pname, float * params) {
    using Fn = void (*)(unsigned int, unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexParameterfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetTexParameteriv, unsigned int target, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexParameteriv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glGetTexParameterxv, unsigned int target, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetTexParameterxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(int32_t, glGetUniformLocation, unsigned int program, const char * name) {
    using Fn = int (*)(unsigned int, const char *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetUniformLocation"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return -1;
    }
    return static_cast<int32_t>(fn(program, name));
}

EXPORT(void, glGetUniformfv, unsigned int program, int location, float * params) {
    using Fn = void (*)(unsigned int, int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetUniformfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, location, params);
}

EXPORT(void, glGetUniformiv, unsigned int program, int location, int * params) {
    using Fn = void (*)(unsigned int, int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetUniformiv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, location, params);
}

EXPORT(void, glGetVertexAttribPointerv, unsigned int index, unsigned int pname, void ** pointer) {
    using Fn = void (*)(unsigned int, unsigned int, void **);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetVertexAttribPointerv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, pname, pointer);
}

EXPORT(void, glGetVertexAttribfv, unsigned int index, unsigned int pname, float * params) {
    using Fn = void (*)(unsigned int, unsigned int, float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetVertexAttribfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, pname, params);
}

EXPORT(void, glGetVertexAttribiv, unsigned int index, unsigned int pname, int * params) {
    using Fn = void (*)(unsigned int, unsigned int, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glGetVertexAttribiv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, pname, params);
}

EXPORT(void, glHint, unsigned int target, unsigned int mode) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glHint"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, mode);
}

EXPORT(uint32_t, glIsBuffer, unsigned int buffer) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsBuffer"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(buffer));
}

EXPORT(uint32_t, glIsEnabled, unsigned int cap) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsEnabled"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(cap));
}

EXPORT(uint32_t, glIsFramebuffer, unsigned int framebuffer) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsFramebuffer"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(framebuffer));
}

EXPORT(uint32_t, glIsFramebufferOES, unsigned int framebuffer) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsFramebufferOES"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(framebuffer));
}

EXPORT(uint32_t, glIsProgram, unsigned int program) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsProgram"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(program));
}

EXPORT(uint32_t, glIsRenderbuffer, unsigned int renderbuffer) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsRenderbuffer"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(renderbuffer));
}

EXPORT(uint32_t, glIsRenderbufferOES, unsigned int renderbuffer) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsRenderbufferOES"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(renderbuffer));
}

EXPORT(uint32_t, glIsShader, unsigned int shader) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsShader"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(shader));
}

EXPORT(uint32_t, glIsTexture, unsigned int texture) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsTexture"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(texture));
}

EXPORT(uint32_t, glIsVertexArrayOES, unsigned int array) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glIsVertexArrayOES"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(array));
}

EXPORT(void, glLightModelf, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightModelf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glLightModelfv, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightModelfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, params);
}

EXPORT(void, glLightModelx, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightModelx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glLightModelxv, unsigned int pname, const int * param) {
    using Fn = void (*)(unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightModelxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glLightf, unsigned int light, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(light, pname, param);
}

EXPORT(void, glLightfv, unsigned int light, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(light, pname, params);
}

EXPORT(void, glLightx, unsigned int light, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(light, pname, param);
}

EXPORT(void, glLightxv, unsigned int light, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLightxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(light, pname, params);
}

EXPORT(void, glLineWidth, float width) {
    using Fn = void (*)(float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLineWidth"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(width);
}

EXPORT(void, glLineWidthx, int width) {
    using Fn = void (*)(int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLineWidthx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(width);
}

EXPORT(void, glLinkProgram, unsigned int program) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLinkProgram"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program);
}

EXPORT(void, glLoadIdentity) {
    using Fn = void (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLoadIdentity"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn();
}

EXPORT(void, glLoadMatrixf, const float * m) {
    using Fn = void (*)(const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLoadMatrixf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(m);
}

EXPORT(void, glLoadMatrixx, const int * m) {
    using Fn = void (*)(const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLoadMatrixx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(m);
}

EXPORT(void, glLogicOp, unsigned int opcode) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glLogicOp"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(opcode);
}

EXPORT(Ptr<void>, glMapBufferOES, unsigned int target, unsigned int access) {
    using Fn = void * (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMapBufferOES"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return Ptr<void>();
    }
    return Ptr<void>(static_cast<Address>(reinterpret_cast<uintptr_t>(fn(target, access))));
}

EXPORT(void, glMaterialf, unsigned int face, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMaterialf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, pname, param);
}

EXPORT(void, glMaterialfv, unsigned int face, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMaterialfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, pname, params);
}

EXPORT(void, glMaterialx, unsigned int face, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMaterialx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, pname, param);
}

EXPORT(void, glMaterialxv, unsigned int face, unsigned int pname, const int * param) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMaterialxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, pname, param);
}

EXPORT(void, glMatrixMode, unsigned int mode) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMatrixMode"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode);
}

EXPORT(void, glMultMatrixf, const float * m) {
    using Fn = void (*)(const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMultMatrixf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(m);
}

EXPORT(void, glMultMatrixx, const int * m) {
    using Fn = void (*)(const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMultMatrixx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(m);
}

EXPORT(void, glMultiDrawArraysEXT, unsigned int mode, const int * first, const int * count, int primcount) {
    using Fn = void (*)(unsigned int, const int *, const int *, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMultiDrawArraysEXT"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode, first, count, primcount);
}

EXPORT(void, glMultiDrawElementsEXT, unsigned int mode, const int * count, unsigned int type, const void *const* indices, int primcount) {
    using Fn = void (*)(unsigned int, const int *, unsigned int, const void *const*, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMultiDrawElementsEXT"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode, count, type, indices, primcount);
}

EXPORT(void, glMultiTexCoord4f, unsigned int target, float s, float t, float r, float q) {
    using Fn = void (*)(unsigned int, float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMultiTexCoord4f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, s, t, r, q);
}

EXPORT(void, glMultiTexCoord4x, unsigned int texture, int s, int t, int r, int q) {
    using Fn = void (*)(unsigned int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glMultiTexCoord4x"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(texture, s, t, r, q);
}

EXPORT(void, glNormal3f, float nx, float ny, float nz) {
    using Fn = void (*)(float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glNormal3f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(nx, ny, nz);
}

EXPORT(void, glNormal3x, int nx, int ny, int nz) {
    using Fn = void (*)(int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glNormal3x"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(nx, ny, nz);
}

EXPORT(void, glNormalPointer, unsigned int type, int stride, const void * pointer) {
    using Fn = void (*)(unsigned int, int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glNormalPointer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(type, stride, pointer);
}

EXPORT(void, glOrthof, float l, float r, float b, float t, float n, float f) {
    using Fn = void (*)(float, float, float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glOrthof"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(l, r, b, t, n, f);
}

EXPORT(void, glOrthox, int l, int r, int b, int t, int n, int f) {
    using Fn = void (*)(int, int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glOrthox"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(l, r, b, t, n, f);
}

EXPORT(void, glPixelStorei, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPixelStorei"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glPointParameterf, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPointParameterf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glPointParameterfv, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPointParameterfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, params);
}

EXPORT(void, glPointParameterx, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPointParameterx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, param);
}

EXPORT(void, glPointParameterxv, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPointParameterxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(pname, params);
}

EXPORT(void, glPointSize, float size) {
    using Fn = void (*)(float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPointSize"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(size);
}

EXPORT(void, glPointSizePointerOES, unsigned int type, int stride, const void * pointer) {
    using Fn = void (*)(unsigned int, int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPointSizePointerOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(type, stride, pointer);
}

EXPORT(void, glPointSizex, int size) {
    using Fn = void (*)(int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPointSizex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(size);
}

EXPORT(void, glPolygonOffset, float factor, float units) {
    using Fn = void (*)(float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPolygonOffset"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(factor, units);
}

EXPORT(void, glPolygonOffsetx, int factor, int units) {
    using Fn = void (*)(int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPolygonOffsetx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(factor, units);
}

EXPORT(void, glPopMatrix) {
    using Fn = void (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPopMatrix"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn();
}

EXPORT(void, glProgramBinaryOES, unsigned int program, unsigned int binaryFormat, const void * binary, int length) {
    using Fn = void (*)(unsigned int, unsigned int, const void *, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glProgramBinaryOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program, binaryFormat, binary, length);
}

EXPORT(void, glPushMatrix) {
    using Fn = void (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glPushMatrix"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn();
}

EXPORT(uint32_t, glQueryMatrixxOES, int * mantissa, int * exponent) {
    using Fn = unsigned int (*)(int *, int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glQueryMatrixxOES"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(mantissa, exponent));
}

EXPORT(void, glReadPixels, int x, int y, int width, int height, unsigned int format, unsigned int type, void * pixels) {
    using Fn = void (*)(int, int, int, int, unsigned int, unsigned int, void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glReadPixels"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, width, height, format, type, pixels);
}

EXPORT(void, glReleaseShaderCompiler) {
    using Fn = void (*)();
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glReleaseShaderCompiler"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn();
}

EXPORT(void, glRenderbufferStorage, unsigned int target, unsigned int internalformat, int width, int height) {
    using Fn = void (*)(unsigned int, unsigned int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glRenderbufferStorage"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, internalformat, width, height);
}

EXPORT(void, glRenderbufferStorageOES, unsigned int target, unsigned int internalformat, int width, int height) {
    using Fn = void (*)(unsigned int, unsigned int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glRenderbufferStorageOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, internalformat, width, height);
}

EXPORT(void, glRotatef, float angle, float x, float y, float z) {
    using Fn = void (*)(float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glRotatef"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(angle, x, y, z);
}

EXPORT(void, glRotatex, int angle, int x, int y, int z) {
    using Fn = void (*)(int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glRotatex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(angle, x, y, z);
}

EXPORT(void, glSampleCoverage, float value, unsigned char invert) {
    using Fn = void (*)(float, unsigned char);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glSampleCoverage"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(value, invert);
}

EXPORT(void, glSampleCoveragex, int value, unsigned char invert) {
    using Fn = void (*)(int, unsigned char);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glSampleCoveragex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(value, invert);
}

EXPORT(void, glScalef, float x, float y, float z) {
    using Fn = void (*)(float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glScalef"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z);
}

EXPORT(void, glScalex, int x, int y, int z) {
    using Fn = void (*)(int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glScalex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z);
}

EXPORT(void, glScissor, int x, int y, int width, int height) {
    using Fn = void (*)(int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glScissor"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, width, height);
}

EXPORT(void, glShadeModel, unsigned int mode) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glShadeModel"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mode);
}

EXPORT(void, glShaderSource, unsigned int shader, int count, const char *const* string, const int * length) {
    using Fn = void (*)(unsigned int, int, const char *const*, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glShaderSource"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(shader, count, string, length);
}

EXPORT(void, glStencilFunc, unsigned int func, int ref, unsigned int mask) {
    using Fn = void (*)(unsigned int, int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glStencilFunc"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(func, ref, mask);
}

EXPORT(void, glStencilFuncSeparate, unsigned int face, unsigned int func, int ref, unsigned int mask) {
    using Fn = void (*)(unsigned int, unsigned int, int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glStencilFuncSeparate"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, func, ref, mask);
}

EXPORT(void, glStencilMask, unsigned int mask) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glStencilMask"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(mask);
}

EXPORT(void, glStencilMaskSeparate, unsigned int face, unsigned int mask) {
    using Fn = void (*)(unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glStencilMaskSeparate"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, mask);
}

EXPORT(void, glStencilOp, unsigned int fail, unsigned int zfail, unsigned int zpass) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glStencilOp"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(fail, zfail, zpass);
}

EXPORT(void, glStencilOpSeparate, unsigned int face, unsigned int sfail, unsigned int dpfail, unsigned int dppass) {
    using Fn = void (*)(unsigned int, unsigned int, unsigned int, unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glStencilOpSeparate"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(face, sfail, dpfail, dppass);
}

EXPORT(void, glTexCoordPointer, int size, unsigned int type, int stride, const void * pointer) {
    using Fn = void (*)(int, unsigned int, int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexCoordPointer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(size, type, stride, pointer);
}

EXPORT(void, glTexEnvf, unsigned int target, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexEnvf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, param);
}

EXPORT(void, glTexEnvfv, unsigned int target, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexEnvfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glTexEnvi, unsigned int target, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexEnvi"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, param);
}

EXPORT(void, glTexEnviv, unsigned int target, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexEnviv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glTexEnvx, unsigned int target, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexEnvx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, param);
}

EXPORT(void, glTexEnvxv, unsigned int target, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexEnvxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glTexGenfOES, unsigned int coord, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexGenfOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, param);
}

EXPORT(void, glTexGenfvOES, unsigned int coord, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexGenfvOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, params);
}

EXPORT(void, glTexGeniOES, unsigned int coord, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexGeniOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, param);
}

EXPORT(void, glTexGenivOES, unsigned int coord, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexGenivOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, params);
}

EXPORT(void, glTexGenxOES, unsigned int coord, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexGenxOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, param);
}

EXPORT(void, glTexGenxvOES, unsigned int coord, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexGenxvOES"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(coord, pname, params);
}

EXPORT(void, glTexImage2D, unsigned int target, int level, int internalformat, int width, int height, int border, unsigned int format, unsigned int type, const void * pixels) {
    using Fn = void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexImage2D"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, level, internalformat, width, height, border, format, type, pixels);
}

EXPORT(void, glTexParameterf, unsigned int target, unsigned int pname, float param) {
    using Fn = void (*)(unsigned int, unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexParameterf"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, param);
}

EXPORT(void, glTexParameterfv, unsigned int target, unsigned int pname, const float * params) {
    using Fn = void (*)(unsigned int, unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexParameterfv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glTexParameteri, unsigned int target, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexParameteri"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, param);
}

EXPORT(void, glTexParameteriv, unsigned int target, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexParameteriv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glTexParameterx, unsigned int target, unsigned int pname, int param) {
    using Fn = void (*)(unsigned int, unsigned int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexParameterx"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, param);
}

EXPORT(void, glTexParameterxv, unsigned int target, unsigned int pname, const int * params) {
    using Fn = void (*)(unsigned int, unsigned int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexParameterxv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, pname, params);
}

EXPORT(void, glTexSubImage2D, unsigned int target, int level, int xoffset, int yoffset, int width, int height, unsigned int format, unsigned int type, const void * pixels) {
    using Fn = void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTexSubImage2D"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(target, level, xoffset, yoffset, width, height, format, type, pixels);
}

EXPORT(void, glTranslatef, float x, float y, float z) {
    using Fn = void (*)(float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTranslatef"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z);
}

EXPORT(void, glTranslatex, int x, int y, int z) {
    using Fn = void (*)(int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glTranslatex"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, z);
}

EXPORT(void, glUniform1f, int location, float v0) {
    using Fn = void (*)(int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform1f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0);
}

EXPORT(void, glUniform1fv, int location, int count, const float * value) {
    using Fn = void (*)(int, int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform1fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniform1i, int location, int v0) {
    using Fn = void (*)(int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform1i"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0);
}

EXPORT(void, glUniform1iv, int location, int count, const int * value) {
    using Fn = void (*)(int, int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform1iv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniform2f, int location, float v0, float v1) {
    using Fn = void (*)(int, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform2f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0, v1);
}

EXPORT(void, glUniform2fv, int location, int count, const float * value) {
    using Fn = void (*)(int, int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform2fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniform2i, int location, int v0, int v1) {
    using Fn = void (*)(int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform2i"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0, v1);
}

EXPORT(void, glUniform2iv, int location, int count, const int * value) {
    using Fn = void (*)(int, int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform2iv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniform3f, int location, float v0, float v1, float v2) {
    using Fn = void (*)(int, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform3f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0, v1, v2);
}

EXPORT(void, glUniform3fv, int location, int count, const float * value) {
    using Fn = void (*)(int, int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform3fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniform3i, int location, int v0, int v1, int v2) {
    using Fn = void (*)(int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform3i"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0, v1, v2);
}

EXPORT(void, glUniform3iv, int location, int count, const int * value) {
    using Fn = void (*)(int, int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform3iv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniform4f, int location, float v0, float v1, float v2, float v3) {
    using Fn = void (*)(int, float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform4f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0, v1, v2, v3);
}

EXPORT(void, glUniform4fv, int location, int count, const float * value) {
    using Fn = void (*)(int, int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform4fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniform4i, int location, int v0, int v1, int v2, int v3) {
    using Fn = void (*)(int, int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform4i"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, v0, v1, v2, v3);
}

EXPORT(void, glUniform4iv, int location, int count, const int * value) {
    using Fn = void (*)(int, int, const int *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniform4iv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, value);
}

EXPORT(void, glUniformMatrix2fv, int location, int count, unsigned char transpose, const float * value) {
    using Fn = void (*)(int, int, unsigned char, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniformMatrix2fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, transpose, value);
}

EXPORT(void, glUniformMatrix3fv, int location, int count, unsigned char transpose, const float * value) {
    using Fn = void (*)(int, int, unsigned char, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniformMatrix3fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, transpose, value);
}

EXPORT(void, glUniformMatrix4fv, int location, int count, unsigned char transpose, const float * value) {
    using Fn = void (*)(int, int, unsigned char, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUniformMatrix4fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(location, count, transpose, value);
}

EXPORT(uint32_t, glUnmapBufferOES, unsigned int target) {
    using Fn = unsigned char (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUnmapBufferOES"));
    if (!fn) {
        pvr_gl_missing(export_name);
        return 0;
    }
    return static_cast<uint32_t>(fn(target));
}

EXPORT(void, glUseProgram, unsigned int program) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glUseProgram"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program);
}

EXPORT(void, glValidateProgram, unsigned int program) {
    using Fn = void (*)(unsigned int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glValidateProgram"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(program);
}

EXPORT(void, glVertexAttrib1f, unsigned int index, float x) {
    using Fn = void (*)(unsigned int, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib1f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, x);
}

EXPORT(void, glVertexAttrib1fv, unsigned int index, const float * v) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib1fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, v);
}

EXPORT(void, glVertexAttrib2f, unsigned int index, float x, float y) {
    using Fn = void (*)(unsigned int, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib2f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, x, y);
}

EXPORT(void, glVertexAttrib2fv, unsigned int index, const float * v) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib2fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, v);
}

EXPORT(void, glVertexAttrib3f, unsigned int index, float x, float y, float z) {
    using Fn = void (*)(unsigned int, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib3f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, x, y, z);
}

EXPORT(void, glVertexAttrib3fv, unsigned int index, const float * v) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib3fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, v);
}

EXPORT(void, glVertexAttrib4f, unsigned int index, float x, float y, float z, float w) {
    using Fn = void (*)(unsigned int, float, float, float, float);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib4f"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, x, y, z, w);
}

EXPORT(void, glVertexAttrib4fv, unsigned int index, const float * v) {
    using Fn = void (*)(unsigned int, const float *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttrib4fv"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, v);
}

EXPORT(void, glVertexAttribPointer, unsigned int index, int size, unsigned int type, unsigned char normalized, int stride, const void * pointer) {
    using Fn = void (*)(unsigned int, int, unsigned int, unsigned char, int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexAttribPointer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(index, size, type, normalized, stride, pointer);
}

EXPORT(void, glVertexPointer, int size, unsigned int type, int stride, const void * pointer) {
    using Fn = void (*)(int, unsigned int, int, const void *);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glVertexPointer"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(size, type, stride, pointer);
}

EXPORT(void, glViewport, int x, int y, int width, int height) {
    using Fn = void (*)(int, int, int, int);
    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc("glViewport"));
    if (!fn) {
        return pvr_gl_missing(export_name);
    }
    fn(x, y, width, height);
}
