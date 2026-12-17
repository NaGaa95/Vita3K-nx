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

// The GL functions of PVR_PSP2 ports that are not a plain call into Mesa's
// (gen_pvr.py leaves these out of PvrGles.cpp):
//  - PVRTC textures (GL_IMG_texture_compression_pvrtc), which only PowerVR
//    GPUs read: decoded here and uploaded as plain ones (RGB565 for the opaque
//    formats, RGBA8888 for the others). The decoder is the one written for the
//    CoD: World at War Zombies port (aks796, MIT).
//  - IMG's multisampled render targets, which Mesa does not have: made as
//    plain ones (no multisampling).
//  - OES_matrix_palette, which Mesa does not have, and SGX shader binaries
//    (glShaderBinary), which only the PowerVR driver reads: logged.

#include "PvrPsp2.h"

#include <util/log.h>

#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace {

// --- PVRTC1, as the format is described: 64-bit words, each a 4x4 (4 bpp) or
// 8x4 (2 bpp) block, in Morton order; a word has two colours (A: RGB554 or
// ARGB3443, B: RGB555 or ARGB3444), a mode bit and 32 bits of modulation. A
// pixel's two colours are the bilinear blend of the colours of the four words
// around it (each word's colour sits at its block's centre); the modulation
// picks the mix of the two.

struct Col {
    int r, g, b, a; // r, g, b: 5 bits; a: 4 bits
};

Col colour_a(uint32_t c) {
    Col o;
    if (c & 0x8000) {
        o.r = (c >> 10) & 31;
        o.g = (c >> 5) & 31;
        o.b = ((c >> 1) & 15) << 1 | ((c >> 4) & 1);
        o.a = 15;
    } else {
        o.a = ((c >> 12) & 7) << 1;
        o.r = ((c >> 8) & 15) << 1 | ((c >> 11) & 1);
        o.g = ((c >> 4) & 15) << 1 | ((c >> 7) & 1);
        o.b = ((c >> 1) & 7) << 2 | ((c >> 2) & 3);
    }
    return o;
}

Col colour_b(uint32_t c) {
    Col o;
    if (c & 0x80000000u) {
        o.r = (c >> 26) & 31;
        o.g = (c >> 21) & 31;
        o.b = (c >> 16) & 31;
        o.a = 15;
    } else {
        o.a = ((c >> 28) & 7) << 1;
        o.r = ((c >> 24) & 15) << 1 | ((c >> 27) & 1);
        o.g = ((c >> 20) & 15) << 1 | ((c >> 23) & 1);
        o.b = ((c >> 16) & 15) << 1 | ((c >> 19) & 1);
    }
    return o;
}

// A word's place in the data: x and y interleaved (y in the low bit) up to the
// smaller size, the larger one's remaining bits above.
uint32_t twiddle(uint32_t nx, uint32_t ny, uint32_t x, uint32_t y) {
    uint32_t min = nx < ny ? nx : ny, out = 0, shift = 0;
    for (uint32_t bit = 1; bit < min; bit <<= 1, shift++) {
        if (y & bit)
            out |= 1u << (2 * shift);
        if (x & bit)
            out |= 1u << (2 * shift + 1);
    }
    const uint32_t rest = (nx < ny ? y : x) >> shift;
    return out | rest << (2 * shift);
}

int next_pow2_min2(int v) {
    int p = 2;
    while (p < v)
        p <<= 1;
    return p;
}

// A PVRTC1 image of w x h to RGBA8888 rows (top first). bpp2: the 2 bpp format.
bool pvrtc_decode(const uint8_t *data, int image_size, int w, int h, bool bpp2, uint8_t *out) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || image_size < 0)
        return false;
    const int bw = bpp2 ? 8 : 4, bh = 4;
    // Round up to a power of two so twiddle() stays in [0, nx * ny) and W >= w, H >= h.
    const int nx = next_pow2_min2((w + bw - 1) / bw);
    const int ny = next_pow2_min2((h + bh - 1) / bh);
    if (static_cast<size_t>(image_size) < 8 * static_cast<size_t>(nx) * static_cast<size_t>(ny))
        return false;
    const int W = nx * bw, H = ny * bh;
    std::vector<Col> ca(static_cast<size_t>(nx) * ny), cb(static_cast<size_t>(nx) * ny);
    std::vector<uint8_t> mode(static_cast<size_t>(nx) * ny);
    std::vector<int8_t> mod(static_cast<size_t>(W) * H); // 0..8 per pixel, 14 punch-through
    static const int rep[4] = { 0, 3, 5, 8 };

    // The words: colours, modes, and the stored modulation values (2 bpp
    // interpolated modes: value index 0..3 at the stored pixels, -1 elsewhere).
    for (int by = 0; by < ny; by++)
        for (int bx = 0; bx < nx; bx++) {
            const uint8_t *p = data + 8 * twiddle(static_cast<uint32_t>(nx), static_cast<uint32_t>(ny), static_cast<uint32_t>(bx), static_cast<uint32_t>(by));
            uint32_t m = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
            const uint32_t c = uint32_t(p[4]) | uint32_t(p[5]) << 8 | uint32_t(p[6]) << 16 | uint32_t(p[7]) << 24;
            const int i = by * nx + bx;
            ca[i] = colour_a(c);
            cb[i] = colour_b(c);
            int md = static_cast<int>(c & 1);
            if (!bpp2) {
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 4; x++, m >>= 2) {
                        const int v = static_cast<int>(m & 3);
                        mod[(by * 4 + y) * W + bx * 4 + x] = static_cast<int8_t>(md ? (v == 0 ? 0 : v == 1 ? 4 : v == 2 ? 14 : 8) : rep[v]);
                    }
            } else if (!md) { // one bit a pixel
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 8; x++, m >>= 1)
                        mod[(by * 4 + y) * W + bx * 8 + x] = static_cast<int8_t>((m & 1) ? 8 : 0);
            } else { // two bits for every other pixel; the rest from their neighbours
                if (m & 1) {
                    md = (m & (1u << 20)) ? 3 : 2; // V only : H only
                    if (m & (1u << 21))
                        m |= 1u << 20;
                    else
                        m &= ~(1u << 20);
                }
                if (m & 2)
                    m |= 1;
                else
                    m &= ~1u;
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 8; x++)
                        if (((x ^ y) & 1) == 0) {
                            mod[(by * 4 + y) * W + bx * 8 + x] = static_cast<int8_t>(rep[m & 3]);
                            m >>= 2;
                        } else {
                            mod[(by * 4 + y) * W + bx * 8 + x] = -1;
                        }
            }
            mode[i] = static_cast<uint8_t>(md);
        }
    if (bpp2) // the interpolated pixels, from the stored ones around them (wrapping)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                if (mod[y * W + x] >= 0)
                    continue;
                const int md = mode[(y / 4) * nx + x / 8];
                const int l = mod[y * W + (x + W - 1) % W], r = mod[y * W + (x + 1) % W];
                const int u = mod[((y + H - 1) % H) * W + x], d = mod[((y + 1) % H) * W + x];
                mod[y * W + x] = static_cast<int8_t>(md == 1 ? (l + r + u + d + 2) / 4 : md == 2 ? (l + r + 1) / 2 : (u + d + 1) / 2);
            }

    // The pixels.
    const int area = bw * bh;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int px = x - bw / 2 + W, py = y - bh / 2 + H; // from the first word's centre, kept positive
            const int bx0 = (px / bw) % nx, by0 = (py / bh) % ny, bx1 = (bx0 + 1) % nx, by1 = (by0 + 1) % ny;
            const int fx = px % bw, fy = py % bh;
            const int wp = (bw - fx) * (bh - fy), wq = fx * (bh - fy), wr = (bw - fx) * fy, ws = fx * fy;
            const int ip = by0 * nx + bx0, iq = by0 * nx + bx1, ir = by1 * nx + bx0, is = by1 * nx + bx1;
            const auto lerp = [&](const std::vector<Col> &arr, int Col::*f) {
                return arr[ip].*f * wp + arr[iq].*f * wq + arr[ir].*f * wr + arr[is].*f * ws;
            };
            // 5-bit (x area) -> 8-bit: v * 33 / 4; 4-bit alpha: v * 17.
            const int ar = lerp(ca, &Col::r) * 33 / (4 * area), ag = lerp(ca, &Col::g) * 33 / (4 * area);
            const int ab = lerp(ca, &Col::b) * 33 / (4 * area), aa = lerp(ca, &Col::a) * 17 / area;
            const int br = lerp(cb, &Col::r) * 33 / (4 * area), bg = lerp(cb, &Col::g) * 33 / (4 * area);
            const int bb = lerp(cb, &Col::b) * 33 / (4 * area), ba = lerp(cb, &Col::a) * 17 / area;
            int k = mod[y * W + x];
            bool punch = false;
            if (k == 14) {
                k = 4;
                punch = true;
            }
            uint8_t *o = out + 4 * (static_cast<size_t>(y) * w + x);
            o[0] = static_cast<uint8_t>((ar * (8 - k) + br * k) / 8);
            o[1] = static_cast<uint8_t>((ag * (8 - k) + bg * k) / 8);
            o[2] = static_cast<uint8_t>((ab * (8 - k) + bb * k) / 8);
            o[3] = punch ? 0 : static_cast<uint8_t>((aa * (8 - k) + ba * k) / 8);
        }
    return true;
}

// --- The GL side.

constexpr unsigned PVRTC_RGB_4BPP = 0x8C00, PVRTC_RGB_2BPP = 0x8C01, PVRTC_RGBA_4BPP = 0x8C02, PVRTC_RGBA_2BPP = 0x8C03,
                   PVRTC2_2BPP = 0x9137, PVRTC2_4BPP = 0x9138;
constexpr unsigned GL_RGB_ = 0x1907, GL_RGBA_ = 0x1908, GL_UNSIGNED_BYTE_ = 0x1401, GL_UNSIGNED_SHORT_5_6_5_ = 0x8363,
                   GL_UNPACK_ALIGNMENT_ = 0x0CF5;

bool is_pvrtc(unsigned format) {
    return format >= PVRTC_RGB_4BPP && format <= PVRTC_RGBA_2BPP;
}

template <typename Fn>
Fn gl(const char *name) {
    return reinterpret_cast<Fn>(pvr_gl_proc(name));
}

// The image as the plain upload: its pixels, and the format and type they are in.
struct Plain {
    std::vector<uint8_t> pixels;
    unsigned format = 0, type = 0;
};

bool decode(unsigned format, int w, int h, int image_size, const void *data, Plain &out) {
    if (w <= 0 || h <= 0 || !data)
        return false;
    const bool bpp2 = format == PVRTC_RGB_2BPP || format == PVRTC_RGBA_2BPP;
    const bool opaque = format == PVRTC_RGB_4BPP || format == PVRTC_RGB_2BPP;
    out.pixels.resize(static_cast<size_t>(w) * h * 4);
    if (!pvrtc_decode(static_cast<const uint8_t *>(data), image_size, w, h, bpp2, out.pixels.data()))
        return false;
    if (opaque) { // RGB565, packed in place
        uint16_t *p16 = reinterpret_cast<uint16_t *>(out.pixels.data());
        for (size_t i = 0; i < static_cast<size_t>(w) * h; i++) {
            const uint8_t *s = out.pixels.data() + 4 * i;
            p16[i] = static_cast<uint16_t>((s[0] >> 3) << 11 | (s[1] >> 2) << 5 | s[2] >> 3);
        }
        out.format = GL_RGB_;
        out.type = GL_UNSIGNED_SHORT_5_6_5_;
    } else {
        out.format = GL_RGBA_;
        out.type = GL_UNSIGNED_BYTE_;
    }
    return true;
}

void log_format(unsigned format, int w, int h) {
    static std::mutex mutex;
    static std::vector<unsigned> seen;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        for (const unsigned f : seen)
            if (f == format)
                return;
        seen.push_back(format);
    }
    if (is_pvrtc(format))
        LOG_INFO("PowerVR port: PVRTC textures (format {:#x}, first {}x{}): decoded for Mesa", format, w, h);
    else if (format == PVRTC2_2BPP || format == PVRTC2_4BPP)
        LOG_ERROR("PowerVR port: PVRTC2 textures (format {:#x}) are not decoded: they stay blank", format);
}

// The game's unpack alignment, put back after a decoded upload.
struct UnpackAlignment {
    using GetIntegerv = void (*)(unsigned, int *);
    using PixelStorei = void (*)(unsigned, int);
    PixelStorei store;
    int was = 4;
    UnpackAlignment() {
        static const auto get = gl<GetIntegerv>("glGetIntegerv");
        static const auto cached_store = gl<PixelStorei>("glPixelStorei");
        store = cached_store;
        if (get)
            get(GL_UNPACK_ALIGNMENT_, &was);
        if (store)
            store(GL_UNPACK_ALIGNMENT_, 1);
    }
    ~UnpackAlignment() {
        if (store)
            store(GL_UNPACK_ALIGNMENT_, was);
    }
};

} // namespace

EXPORT(void, glCompressedTexImage2D, unsigned int target, int level, unsigned int internalformat, int width, int height,
    int border, int imageSize, const void *data) {
    using Compressed = void (*)(unsigned, int, unsigned, int, int, int, int, const void *);
    using TexImage = void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    static const auto compressed = gl<Compressed>("glCompressedTexImage2D");
    static const auto tex_image = gl<TexImage>("glTexImage2D");
    if (!compressed || !tex_image)
        return pvr_gl_missing(export_name);
    log_format(internalformat, width, height);
    if (!is_pvrtc(internalformat))
        return compressed(target, level, internalformat, width, height, border, imageSize, data);
    if (!data) {
        if (width < 0 || height < 0)
            return;
        const bool opaque = internalformat == PVRTC_RGB_4BPP || internalformat == PVRTC_RGB_2BPP;
        const unsigned fmt = opaque ? GL_RGB_ : GL_RGBA_;
        const unsigned type = opaque ? GL_UNSIGNED_SHORT_5_6_5_ : GL_UNSIGNED_BYTE_;
        tex_image(target, level, static_cast<int>(fmt), width, height, 0, fmt, type, nullptr);
        return;
    }
    Plain plain;
    if (!decode(internalformat, width, height, imageSize, data, plain))
        return;
    const UnpackAlignment alignment;
    tex_image(target, level, static_cast<int>(plain.format), width, height, 0, plain.format, plain.type, plain.pixels.data());
}

EXPORT(void, glCompressedTexSubImage2D, unsigned int target, int level, int xoffset, int yoffset, int width, int height,
    unsigned int format, int imageSize, const void *data) {
    using Compressed = void (*)(unsigned, int, int, int, int, int, unsigned, int, const void *);
    using TexSubImage = void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    static const auto compressed = gl<Compressed>("glCompressedTexSubImage2D");
    static const auto tex_sub_image = gl<TexSubImage>("glTexSubImage2D");
    if (!compressed || !tex_sub_image)
        return pvr_gl_missing(export_name);
    log_format(format, width, height);
    if (!is_pvrtc(format))
        return compressed(target, level, xoffset, yoffset, width, height, format, imageSize, data);
    Plain plain;
    if (!decode(format, width, height, imageSize, data, plain))
        return;
    const UnpackAlignment alignment;
    tex_sub_image(target, level, xoffset, yoffset, width, height, plain.format, plain.type, plain.pixels.data());
}

// IMG_multisampled_render_to_texture: the same target without multisampling.
EXPORT(void, glFramebufferTexture2DMultisampleIMG, unsigned int target, unsigned int attachment, unsigned int textarget,
    unsigned int texture, int level, int samples) {
    using Fn = void (*)(unsigned, unsigned, unsigned, unsigned, int);
    static const auto fn = gl<Fn>("glFramebufferTexture2D");
    LOG_INFO_ONCE("PowerVR port: its multisampled render targets ({}x) are made without multisampling", samples);
    if (!fn)
        return pvr_gl_missing(export_name);
    fn(target, attachment, textarget, texture, level);
}

EXPORT(void, glRenderbufferStorageMultisampleIMG, unsigned int target, int samples, unsigned int internalformat, int width,
    int height) {
    using Fn = void (*)(unsigned, unsigned, int, int);
    static const auto fn = gl<Fn>("glRenderbufferStorage");
    LOG_INFO_ONCE("PowerVR port: its multisampled render targets ({}x) are made without multisampling", samples);
    if (!fn)
        return pvr_gl_missing(export_name);
    fn(target, internalformat, width, height);
}

// SGX shader binaries: only the PowerVR driver reads them. Mesa says no, as a
// driver without the format does; a game that has the shaders' source too uses it.
EXPORT(void, glShaderBinary, int count, const unsigned int *shaders, unsigned int binaryformat, const void *binary, int length) {
    using Fn = void (*)(int, const unsigned *, unsigned, const void *, int);
    static const auto fn = gl<Fn>("glShaderBinary");
    LOG_WARN_ONCE("PowerVR port: precompiled SGX shaders (glShaderBinary, format {:#x}) cannot run here", binaryformat);
    if (fn)
        fn(count, shaders, binaryformat, binary, length);
}

// OES_matrix_palette (ES 1 skinning): Mesa does not have it.
EXPORT(void, glCurrentPaletteMatrixOES, unsigned int matrixpaletteindex) {
    pvr_gl_missing(export_name);
}

EXPORT(void, glLoadPaletteFromModelViewMatrixOES) {
    pvr_gl_missing(export_name);
}

EXPORT(void, glMatrixIndexPointerOES, int size, unsigned int type, int stride, const void *pointer) {
    pvr_gl_missing(export_name);
}

EXPORT(void, glWeightPointerOES, int size, unsigned int type, int stride, const void *pointer) {
    pvr_gl_missing(export_name);
}
