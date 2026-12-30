// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include "installer_ui.h"

#include <util/log.h>

#include <stb_image.h>
#include <stb_truetype.h>

#include <switch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using Work = InstallerUI::Work;
using Mark = InstallerUI::Mark;
using Clock = std::chrono::steady_clock;

const char *caption_of(Work work) {
    switch (work) {
    case Work::Scan: return "Looking for content";
    case Work::Unpack: return "Unpacking";
    case Work::CleanUp: return "Cleaning up";
    case Work::Firmware: return "Installing firmware";
    case Work::License: return "Adding license";
    case Work::Package: return "Installing package";
    case Work::Archive: return "Installing archive";
    case Work::Folder: return "Installing folder";
    case Work::Decrypt: return "Decrypting";
    case Work::Copy: return "Copying";
    case Work::Install: return "Installing";
    case Work::Update: return "Applying update";
    }
    return "";
}

bool begins_file(Work work) {
    return work >= Work::Firmware && work <= Work::Folder;
}

const char *word_of(Mark mark) {
    switch (mark) {
    case Mark::Done: return "OK";
    case Mark::Skipped: return "SKIPPED";
    case Mark::Failed: return "FAILED";
    case Mark::Info: return "NOTE";
    }
    return "";
}

void log_step(Work work, const std::string &name) {
    LOG_WARN("[installer] == {}{}{}", caption_of(work), name.empty() ? "" : ": ", name);
}

void log_note(Mark mark, const std::string &name, const std::string &text) {
    LOG_WARN("[installer] {}: {}{}{}", word_of(mark), name, name.empty() || text.empty() ? "" : " - ", text);
}

// ---------------------------------------------------------------------------
// Drawing. The emulator has no renderer yet when it installs, so all of it is
// done by the CPU. Coordinates are those of a 1280x720 page, like the launcher's.
// ---------------------------------------------------------------------------

constexpr float PAGE_WIDTH = 1280, PAGE_HEIGHT = 720;

struct Color {
    uint8_t r, g, b, a = 255;
};

// The launcher's (switch-launcher/source/ui_kit.h)
constexpr Color INK{ 244, 248, 252 };
constexpr Color SOFT{ 180, 197, 216 };
constexpr Color ON_INK{ 11, 20, 34 };
constexpr Color TILE{ 17, 29, 49, 240 };
constexpr Color TILE_SELECTED{ 41, 70, 101 };
constexpr Color POPUP{ 19, 32, 54 };
constexpr Color FAINT{ 255, 255, 255, 12 };
constexpr Color BUTTON{ 255, 255, 255, 16 };
constexpr Color ACCENT{ 61, 183, 235 };
constexpr Color BLUE{ 113, 201, 250 };
constexpr Color GREEN{ 122, 212, 165 };
constexpr Color ORANGE{ 235, 177, 108 };
constexpr Color RED{ 253, 161, 160 };
constexpr Color TRACK{ 70, 87, 112 };

struct Box {
    float x, y, w, h;
    bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

struct Segment {
    float x1, y1, x2, y2;
};

// 24 by 24 drawings
constexpr Segment CHIP[] = { { 6.5, 6.5, 17.5, 6.5 }, { 17.5, 6.5, 17.5, 17.5 }, { 17.5, 17.5, 6.5, 17.5 }, { 6.5, 17.5, 6.5, 6.5 },
    { 9.5, 3, 9.5, 6.5 }, { 14.5, 3, 14.5, 6.5 }, { 9.5, 17.5, 9.5, 21 }, { 14.5, 17.5, 14.5, 21 },
    { 3, 9.5, 6.5, 9.5 }, { 3, 14.5, 6.5, 14.5 }, { 17.5, 9.5, 21, 9.5 }, { 17.5, 14.5, 21, 14.5 } };
constexpr Segment FILE_[] = { { 14, 3.5, 6, 3.5 }, { 6, 3.5, 6, 20.5 }, { 6, 20.5, 18, 20.5 }, { 18, 20.5, 18, 7.5 }, { 18, 7.5, 14, 3.5 },
    { 14, 3.5, 14, 7.5 }, { 14, 7.5, 18, 7.5 }, { 9.3, 12, 14.7, 12 }, { 9.3, 16, 14.7, 16 } };
constexpr Segment PACKAGE[] = { { 12, 3, 20, 7.4 }, { 20, 7.4, 20, 16.6 }, { 20, 16.6, 12, 21 }, { 12, 21, 4, 16.6 }, { 4, 16.6, 4, 7.4 }, { 4, 7.4, 12, 3 },
    { 4, 7.4, 12, 11.8 }, { 12, 11.8, 20, 7.4 }, { 12, 11.8, 12, 21 }, { 8, 5.2, 16, 9.6 } };
constexpr Segment FOLDER[] = { { 3.5, 5.5, 9.5, 5.5 }, { 9.5, 5.5, 11.5, 8 }, { 11.5, 8, 20.5, 8 }, { 20.5, 8, 20.5, 19 }, { 20.5, 19, 3.5, 19 }, { 3.5, 19, 3.5, 5.5 } };
constexpr Segment DOWN[] = { { 12, 4, 12, 14.5 }, { 8, 10.5, 12, 14.5 }, { 12, 14.5, 16, 10.5 }, { 4.5, 16, 4.5, 20 }, { 4.5, 20, 19.5, 20 }, { 19.5, 20, 19.5, 16 } };
constexpr Segment CHECK[] = { { 5, 12.5, 9.5, 17 }, { 9.5, 17, 19, 7.5 } };
constexpr Segment CROSS[] = { { 6.5, 6.5, 17.5, 17.5 }, { 17.5, 6.5, 6.5, 17.5 } };
constexpr Segment ATTENTION[] = { { 12, 5.5, 12, 13.5 }, { 12, 18, 12, 18 } };
constexpr Segment INFO[] = { { 12, 10.5, 12, 18.5 }, { 12, 6, 12, 6 } };

std::span<const Segment> icon_of(Work work) {
    switch (work) {
    case Work::Unpack:
    case Work::Update:
        return DOWN;
    case Work::Firmware:
        return CHIP;
    case Work::License:
        return FILE_;
    case Work::Scan:
    case Work::CleanUp:
    case Work::Folder:
    case Work::Copy:
        return FOLDER;
    default:
        return PACKAGE;
    }
}

std::span<const Segment> icon_of(Mark mark) {
    switch (mark) {
    case Mark::Done: return CHECK;
    case Mark::Failed: return CROSS;
    case Mark::Skipped: return ATTENTION;
    default: return INFO;
    }
}

Color color_of(Mark mark) {
    switch (mark) {
    case Mark::Done: return GREEN;
    case Mark::Failed: return RED;
    case Mark::Skipped: return ORANGE;
    default: return BLUE;
    }
}

// The console's own fonts
class Font {
public:
    struct Glyph {
        std::vector<uint8_t> coverage;
        int width = 0, height = 0, left = 0, top = 0;
        float advance = 0;
    };

    Font() {
        if (R_FAILED(plInitialize(PlServiceType_User)))
            return;
        m_open = true;
        for (const PlSharedFontType type : { PlSharedFontType_Standard, PlSharedFontType_ChineseSimplified, PlSharedFontType_ExtChineseSimplified,
                 PlSharedFontType_ChineseTraditional, PlSharedFontType_KO }) {
            PlFontData data = {};
            stbtt_fontinfo face;
            if (R_FAILED(plGetSharedFontByType(&data, type)) || !data.address)
                continue;
            const auto *bytes = static_cast<const unsigned char *>(data.address);
            const int offset = stbtt_GetFontOffsetForIndex(bytes, 0);
            if (offset >= 0 && stbtt_InitFont(&face, bytes, offset))
                m_faces.push_back(face);
        }
    }

    ~Font() {
        if (m_open)
            plExit();
    }

    Font(const Font &) = delete;
    Font &operator=(const Font &) = delete;

    bool ok() const { return !m_faces.empty(); }

    // `phase`: how many quarters of a pixel it begins further right
    const Glyph &glyph(char32_t character, int pixels, bool bold, int phase) {
        const uint64_t key = uint64_t(character) | uint64_t(pixels) << 24 | uint64_t(phase) << 40 | uint64_t(bold) << 48;
        const auto [it, added] = m_glyphs.try_emplace(key);
        Glyph &glyph = it->second;
        if (!added)
            return glyph;
        const stbtt_fontinfo *face = nullptr;
        int index = 0;
        for (const stbtt_fontinfo &candidate : m_faces) {
            index = stbtt_FindGlyphIndex(&candidate, static_cast<int>(character));
            if (index) {
                face = &candidate;
                break;
            }
        }
        if (!face)
            return character == U'?' ? glyph : glyph = this->glyph(U'?', pixels, bold, phase);
        const float scale = stbtt_ScaleForMappingEmToPixels(face, static_cast<float>(pixels));
        const int thicker = bold ? std::max(1, (pixels + 12) / 24) : 0;
        int advance = 0, bearing = 0, right = 0, bottom = 0;
        stbtt_GetGlyphHMetrics(face, index, &advance, &bearing);
        stbtt_GetGlyphBitmapBoxSubpixel(face, index, scale, scale, phase / 4.f, 0, &glyph.left, &glyph.top, &right, &bottom);
        glyph.advance = advance * scale + thicker;
        const int width = right - glyph.left;
        glyph.height = bottom - glyph.top;
        if (width <= 0 || glyph.height <= 0)
            return glyph;
        std::vector<uint8_t> thin(static_cast<size_t>(width) * glyph.height);
        stbtt_MakeGlyphBitmapSubpixel(face, thin.data(), width, glyph.height, width, scale, scale, phase / 4.f, 0, index);
        glyph.width = width + thicker;
        glyph.coverage.resize(static_cast<size_t>(glyph.width) * glyph.height);
        for (int y = 0; y < glyph.height; ++y)
            for (int x = 0; x < width; ++x)
                for (int i = 0; i <= thicker; ++i) {
                    uint8_t &out = glyph.coverage[static_cast<size_t>(y) * glyph.width + x + i];
                    out = std::max(out, thin[static_cast<size_t>(y) * width + x]);
                }
        return glyph;
    }

    // From a line's middle to its baseline
    float baseline(int pixels) const {
        int ascent = 0, descent = 0, gap = 0;
        stbtt_GetFontVMetrics(&m_faces[0], &ascent, &descent, &gap);
        return (ascent + descent) * stbtt_ScaleForMappingEmToPixels(&m_faces[0], static_cast<float>(pixels)) / 2;
    }

private:
    bool m_open = false;
    std::vector<stbtt_fontinfo> m_faces;
    std::unordered_map<uint64_t, Glyph> m_glyphs;
};

std::u32string decode(std::string_view text) {
    std::u32string characters;
    for (size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        int more = first >= 0xF0 ? 3 : first >= 0xE0 ? 2 : first >= 0xC0 ? 1 : 0;
        char32_t character = more ? first & (0x3F >> more) : first;
        for (; more && i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80; --more)
            character = character << 6 | (static_cast<unsigned char>(text[i++]) & 0x3F);
        characters.push_back(more || first < 0x20 || (first >= 0x80 && first < 0xC0) ? U' ' : character);
    }
    return characters;
}

class Canvas {
public:
    Canvas(Font &font, uint32_t *pixels, int width, int height, int stride)
        : m_font(font)
        , m_pixels(pixels)
        , m_width(width)
        , m_height(height)
        , m_stride(stride)
        , m_scale(height / PAGE_HEIGHT)
        , m_bottom(height) {}

    // Only what is between these is drawn.
    void clip(float top, float bottom) {
        m_top = std::clamp(pixel(top), 0, m_height);
        m_bottom = std::clamp(pixel(bottom), 0, m_height);
    }
    void unclip() {
        m_top = 0;
        m_bottom = m_height;
    }

    void copy(const Canvas &from, const Box &box) {
        const int left = pixel(box.x), right = std::min(pixel(box.x + box.w), m_width);
        for (int y = pixel(box.y); y < std::min(pixel(box.y + box.h), m_height); ++y)
            std::copy(from.row(y) + left, from.row(y) + right, row(y) + left);
    }

    void background() {
        // The launcher's: a gradient with two lights, darkened as on its pages
        constexpr std::array<std::array<float, 3>, 3> colors{ { { 8, 51, 104 }, { 12, 82, 139 }, { 6, 39, 82 } } };
        constexpr std::array<float, 3> shade{ 6, 11, 21 };
        struct Light {
            float x, y, size, alpha;
            std::array<float, 3> color;
        };
        constexpr Light lights[] = { { .10f, .43f, 1.18f, 32 / 255.f, { 55, 157, 255 } }, { .84f, .38f, .92f, 24 / 255.f, { 41, 112, 228 } } };
        for (int y = 0; y < m_height; ++y) {
            const float at = (y + .5f) / m_height;
            const int from = at < .52f ? 0 : 1;
            const float amount = from ? (at - .52f) / .48f : at / .52f;
            for (int x = 0; x < m_width; ++x) {
                std::array<float, 3> color;
                for (int i = 0; i < 3; ++i)
                    color[i] = colors[from][i] + (colors[from + 1][i] - colors[from][i]) * amount;
                for (const Light &light : lights) {
                    const float radius = light.size * m_height / 2;
                    const float strength = 1 - std::hypot(x - light.x * m_width, y - light.y * m_height) / radius;
                    if (strength > 0)
                        for (int i = 0; i < 3; ++i)
                            color[i] += (light.color[i] - color[i]) * light.alpha * strength * strength;
                }
                // Without this noise, the dark colours show as bands.
                const float noise = ((x * 5 + y * 3) % 8 + .5f) / 8;
                uint32_t out = 0xFF000000;
                for (int i = 0; i < 3; ++i)
                    out |= static_cast<uint32_t>(color[i] + (shade[i] - color[i]) * (110 / 255.f) + noise) << (i * 8);
                row(y)[x] = out;
            }
        }
    }

    void round(const Box &box, float radius, Color color) {
        const int left = pixel(box.x), top = pixel(box.y), right = pixel(box.x + box.w), bottom = pixel(box.y + box.h);
        const float r = std::min({ radius * m_scale, (right - left) / 2.f, (bottom - top) / 2.f });
        const int corner = std::min(static_cast<int>(std::ceil(r)), (right - left) / 2);
        for (int y = std::max(top, m_top); y < std::min(bottom, m_bottom); ++y) {
            const float dy = std::max(top + r - (y + .5f), y + .5f - (bottom - r));
            if (dy <= 0) {
                span(left, right, y, color, 1);
                continue;
            }
            for (int i = 0; i < corner; ++i) {
                const float coverage = r - std::hypot(std::max(r - (i + .5f), 0.f), dy) + .5f;
                span(left + i, left + i + 1, y, color, coverage);
                span(right - 1 - i, right - i, y, color, coverage);
            }
            span(left + corner, right - corner, y, color, r - dy + .5f);
        }
    }

    // A drawing around (x, y)
    void icon(std::span<const Segment> lines, float x, float y, float size, Color color, float width = 1.7f) {
        const float unit = size * m_scale / 24, half = width * unit / 2;
        const float left = x * m_scale - 12 * unit, top = y * m_scale - 12 * unit;
        for (int py = std::max(static_cast<int>(top), m_top); py < std::min(static_cast<int>(top + 24 * unit) + 1, m_bottom); ++py) {
            for (int px = static_cast<int>(left); px <= static_cast<int>(left + 24 * unit); ++px) {
                float nearest = half + 1;
                for (const Segment &line : lines) {
                    const float ax = left + line.x1 * unit, ay = top + line.y1 * unit, bx = (line.x2 - line.x1) * unit, by = (line.y2 - line.y1) * unit;
                    const float cx = px + .5f - ax, cy = py + .5f - ay, length = bx * bx + by * by;
                    const float at = length > 0 ? std::clamp((cx * bx + cy * by) / length, 0.f, 1.f) : 0.f;
                    nearest = std::min(nearest, std::hypot(cx - bx * at, cy - by * at));
                }
                span(px, px + 1, py, color, half - nearest + .5f);
            }
        }
    }

    // A picture, made smaller, with round corners
    void picture(const uint8_t *rgb, int width, int height, const Box &box, float radius) {
        const int left = pixel(box.x), top = pixel(box.y), w = pixel(box.x + box.w) - left, h = pixel(box.y + box.h) - top;
        const float r = radius * m_scale;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int x1 = x * width / w, x2 = std::max((x + 1) * width / w, x1 + 1), y1 = y * height / h, y2 = std::max((y + 1) * height / h, y1 + 1);
                std::array<int, 3> sum{};
                for (int sy = y1; sy < y2; ++sy)
                    for (int sx = x1; sx < x2; ++sx)
                        for (int i = 0; i < 3; ++i)
                            sum[i] += rgb[(static_cast<size_t>(sy) * width + sx) * 3 + i];
                const int count = (x2 - x1) * (y2 - y1);
                const float dx = std::max({ r - (x + .5f), x + .5f - (w - r), 0.f }), dy = std::max({ r - (y + .5f), y + .5f - (h - r), 0.f });
                span(left + x, left + x + 1, top + y, { uint8_t(sum[0] / count), uint8_t(sum[1] / count), uint8_t(sum[2] / count) }, r - std::hypot(dx, dy) + .5f);
            }
        }
    }

    float text_width(const std::u32string &text, float size, bool bold = false) {
        float width = 0;
        for (const char32_t character : text)
            width += m_font.glyph(character, pixel(size), bold, 0).advance;
        return width / m_scale;
    }
    float text_width(std::string_view text, float size, bool bold = false) { return text_width(decode(text), size, bold); }

    // One line in the middle of the box's height; align: -1 left, 0 middle, 1 right
    void text(const Box &box, std::string_view text, float size, Color color, int align = -1, bool bold = false) {
        std::u32string line = decode(text);
        shorten(line, box.w, size, bold);
        float x = (box.x + (align < 0 ? 0 : (box.w - text_width(line, size, bold)) / (align ? 1 : 2))) * m_scale;
        const int pixels = pixel(size), baseline = static_cast<int>(std::lround((box.y + box.h / 2) * m_scale + m_font.baseline(pixels)));
        for (const char32_t character : line) {
            const float start = std::floor(x);
            const Font::Glyph &glyph = m_font.glyph(character, pixels, bold, static_cast<int>((x - start) * 4));
            for (int y = 0; y < glyph.height; ++y) {
                const int to = baseline + glyph.top + y;
                if (to < m_top || to >= m_bottom)
                    continue;
                for (int i = 0; i < glyph.width; ++i)
                    if (const uint8_t coverage = glyph.coverage[static_cast<size_t>(y) * glyph.width + i])
                        span(static_cast<int>(start) + glyph.left + i, static_cast<int>(start) + glyph.left + i + 1, to, color, coverage / 255.f);
            }
            x += glyph.advance;
        }
    }

    std::vector<std::string> wrap(std::string_view text, float width, float size, size_t most) {
        std::vector<std::string> lines;
        const auto fits = [&](std::string_view line) { return text_width(line, size) <= width; };
        while (!text.empty() && lines.size() < most) {
            size_t end = 0;
            for (size_t next = 0; next < text.size();) {
                next = std::min(text.find(' ', next + 1), text.size());
                if (!fits(text.substr(0, next)))
                    break;
                end = next;
            }
            if (!end) {
                // A word that is longer than a line
                for (size_t next = 1; next <= text.size() && fits(text.substr(0, next)); ++next)
                    if (next == text.size() || (static_cast<unsigned char>(text[next]) & 0xC0) != 0x80)
                        end = next;
                end = std::max<size_t>(end, 1);
            }
            if (lines.size() + 1 == most)
                end = text.size(); // (is shortened)
            lines.emplace_back(text.substr(0, end));
            text.remove_prefix(end);
            text.remove_prefix(std::min(text.find_first_not_of(' '), text.size()));
        }
        return lines;
    }

private:
    int pixel(float value) const { return static_cast<int>(std::lround(value * m_scale)); }
    uint32_t *row(int y) const { return m_pixels + static_cast<size_t>(y) * m_stride; }

    void span(int left, int right, int y, Color color, float coverage) {
        const auto alpha = static_cast<uint32_t>(std::clamp(coverage, 0.f, 1.f) * color.a / 255.f * 256 + .5f);
        left = std::max(left, 0);
        right = std::min(right, m_width);
        if (!alpha || y < 0 || y >= m_height)
            return;
        const uint32_t over = color.r | color.g << 8 | color.b << 16;
        const uint32_t rb = (over & 0xFF00FF) * alpha, g = (over & 0xFF00) * alpha, rest = 256 - alpha;
        uint32_t *const out = row(y);
        for (int x = left; x < right; ++x)
            out[x] = 0xFF000000 | (((out[x] & 0xFF00FF) * rest + rb) >> 8 & 0xFF00FF) | (((out[x] & 0xFF00) * rest + g) >> 8 & 0xFF00);
    }

    // Leaves out the middle of text that is too long: file names differ at their ends.
    void shorten(std::u32string &text, float width, float size, bool bold) {
        if (text_width(text, size, bold) <= width)
            return;
        const std::u32string tail = text.substr(text.size() - std::min<size_t>(text.size() / 3, 14));
        text.resize(text.size() - tail.size());
        const float room = width - text_width(U"\u2026" + tail, size, bold);
        while (!text.empty() && text_width(text, size, bold) > room)
            text.pop_back();
        text += U"\u2026" + tail;
    }

    Font &m_font;
    uint32_t *m_pixels;
    int m_width, m_height, m_stride;
    float m_scale;
    int m_top = 0, m_bottom;
};

// ---------------------------------------------------------------------------
// The page. The installation runs in the caller's thread, and this in its own:
// something moves on the screen even while a file takes minutes, and the
// console's messages (HOME, sleep, overlays) are always answered.
// ---------------------------------------------------------------------------

constexpr float MARGIN = 60;
constexpr Box CARD{ MARGIN, 100, PAGE_WIDTH - 2 * MARGIN, 186 };
constexpr Box LIST{ MARGIN, 302, PAGE_WIDTH - 2 * MARGIN, 338 };
constexpr float LIST_PADDING = 12, LIST_VIEW = LIST.h - 2 * LIST_PADDING;
constexpr float CARD_TEXT = CARD.x + 152;
constexpr Box MOVING{ CARD_TEXT, CARD.y + 100, CARD.x + CARD.w - 28 - CARD_TEXT, 66 }; // the bar, the percentage and the time
constexpr Box CONTINUE{ CARD.x + CARD.w - 28 - 230, CARD.y + (CARD.h - 60) / 2, 230, 60 };
constexpr auto ANSWER_TIME = std::chrono::seconds(60);
constexpr auto CONTINUE_TIME = std::chrono::seconds(5);

std::string clock_text(int64_t seconds) {
    char text[32];
    if (seconds >= 3600)
        std::snprintf(text, sizeof(text), "%d:%02d:%02d", int(seconds / 3600), int(seconds / 60 % 60), int(seconds % 60));
    else
        std::snprintf(text, sizeof(text), "%d:%02d", int(seconds / 60), int(seconds % 60));
    return text;
}

class PageUI final : public InstallerUI {
public:
    PageUI() {
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&m_pad);
        hidInitializeTouchScreen();
        if (!m_font.ok())
            return;
#ifdef __SWITCH2__
        const bool large = true; // its own screen has 1080 lines too
#else
        const bool large = appletGetOperationMode() == AppletOperationMode_Console;
#endif
        m_width = large ? 1920 : 1280;
        m_height = large ? 1080 : 720;
        NWindow *const window = nwindowGetDefault();
        if (!window || R_FAILED(framebufferCreate(&m_framebuffer, window, m_width, m_height, PIXEL_FORMAT_RGBA_8888, 2)))
            return;
        if (R_FAILED(framebufferMakeLinear(&m_framebuffer))) {
            framebufferClose(&m_framebuffer);
            return;
        }
        const size_t pixels = static_cast<size_t>(m_width) * m_height;
        m_background.resize(pixels);
        m_page.resize(pixels);
        draw_background();
        m_open = true;
        m_thread = std::thread([this] { run(); });
    }

    ~PageUI() override {
        if (!m_open)
            return;
        m_stop = true;
        m_thread.join();
        framebufferClose(&m_framebuffer);
    }

    bool ok() const { return m_open; }

    void count(size_t files) override {
        change([&](State &state) {
            state.count = files;
            state.index = 0;
        });
    }

    void step(Work work, const std::string &name) override {
        log_step(work, name);
        m_progress = 0;
        change([&](State &state) {
            state.work = work;
            state.name = name;
            if (state.count && begins_file(work))
                state.index = std::min(state.index + 1, state.count);
        });
    }

    void progress(int percent) override { m_progress = std::clamp(percent, 0, 100); }

    void note(Mark mark, const std::string &text, const std::string &name) override {
        change([&](State &state) {
            const std::string &subject = name.empty() ? state.name : name;
            log_note(mark, subject, text);
            state.rows.push_back({ mark, subject, text });
        });
    }

    bool confirm(const std::string &title, const std::string &text, const std::string &yes, const std::string &no) override {
        change([&](State &state) {
            state.question = { title, text, yes, no };
            state.until = Clock::now() + ANSWER_TIME;
        });
        const bool answer = wait();
        LOG_WARN("[installer] {} -> {}", title, answer ? yes : no);
        change([](State &state) {
            state.question.reset();
            state.until.reset();
        });
        return answer;
    }

    void done(Mark mark, const std::string &title, const std::string &text) override {
        LOG_WARN("[installer] {} {}", title, text);
        // The console may sleep again.
        appletSetMediaPlaybackState(false);
        change([&](State &state) {
            state.result = { mark, title, text };
            const bool read = mark != Mark::Done || std::ranges::any_of(state.rows, [](const Row &row) { return row.mark != Mark::Done && row.mark != Mark::Info; });
            if (!read)
                state.until = Clock::now() + CONTINUE_TIME;
        });
        wait();
    }

    bool closing() override { return m_closing; }

private:
    struct Row {
        Mark mark;
        std::string name, text;
    };
    struct Question {
        std::string title, text, yes, no;
    };
    struct State {
        Work work = Work::Scan;
        std::string name;
        size_t index = 0, count = 0;
        std::vector<Row> rows;
        std::optional<Question> question;
        std::optional<Row> result;
        std::optional<Clock::time_point> until; // when the question or the end stops waiting
    };

    template <typename Edit>
    void change(Edit edit) {
        const std::lock_guard lock(m_lock);
        edit(m_state);
        ++m_version;
        m_answer.reset();
    }

    bool wait() {
        std::unique_lock lock(m_lock);
        m_answered.wait(lock, [&] { return m_answer.has_value() || m_closing; });
        return m_answer.value_or(false);
    }

    void answer(bool yes) {
        const std::lock_guard lock(m_lock);
        // (not one for what the caller has replaced meanwhile)
        if (m_version == m_shown)
            m_answer = yes;
        m_answered.notify_all();
    }

    void run() {
        // Next to the installation, and off the system's core
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 0b0111u);
        while (!m_stop) {
            if (!appletMainLoop() && !m_closing) {
                const std::lock_guard lock(m_lock);
                m_closing = true;
                m_answered.notify_all();
            }
            {
                const std::lock_guard lock(m_lock);
                if (m_shown != m_version) {
                    const bool asked = view.question.has_value();
                    view = m_state;
                    m_shown = m_version;
                    m_dirty = true;
                    if (view.question && !asked)
                        m_yes = true;
                }
            }
            input();
            const int left = view.until ? static_cast<int>(std::chrono::ceil<std::chrono::seconds>(*view.until - Clock::now()).count()) : 0;
            if (left != m_left) {
                m_left = left;
                m_dirty = true;
                if (view.until && left <= 0)
                    answer(false);
            }
            draw();
            svcSleepThread(33'000'000);
        }
    }

    bool waiting() const { return view.question || view.result; }

    void input() {
        padUpdate(&m_pad);
        const u64 down = padGetButtonsDown(&m_pad), held = padGetButtons(&m_pad);
        std::optional<std::pair<float, float>> tap;
        HidTouchScreenState touch = {};
        hidGetTouchScreenStates(&touch, 1);
        if (touch.count) {
            const float x = touch.touches[0].x, y = touch.touches[0].y;
            if (!m_touching) {
                m_touching = true;
                m_dragged = false;
                m_touch_y = y;
            }
            if (m_dragged || std::abs(y - m_touch_y) > 14) {
                m_dragged = true;
                scroll(m_touch_y - y);
                m_touch_y = y;
            }
            m_touch = { x, y };
        } else if (m_touching) {
            m_touching = false;
            if (!m_dragged)
                tap = m_touch;
        }

        if (view.question) {
            const auto [no, yes] = answer_buttons(question_box());
            if (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) {
                m_yes = (down & HidNpadButton_AnyRight) != 0;
                m_dirty = true;
            }
            if (down & HidNpadButton_A)
                answer(m_yes);
            else if (down & HidNpadButton_B || (tap && no.contains(tap->first, tap->second)))
                answer(false);
            else if (tap && yes.contains(tap->first, tap->second))
                answer(true);
            return;
        }
        if (view.result && (down & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus) || (tap && CONTINUE.contains(tap->first, tap->second))))
            answer(true);
        if (held & HidNpadButton_AnyUp)
            scroll(-16);
        else if (held & HidNpadButton_AnyDown)
            scroll(16);
    }

    void scroll(float distance) {
        const float most = std::max(0.f, m_rows_height - LIST_VIEW), before = m_scroll;
        m_scroll = std::clamp(m_scroll + distance, 0.f, most);
        m_follow = m_scroll >= most;
        m_dirty |= m_scroll != before;
    }

    Canvas canvas(std::vector<uint32_t> &pixels) { return { m_font, pixels.data(), m_width, m_height, m_width }; }

    void draw_background() {
        Canvas out = canvas(m_background);
        out.background();
        int width = 0, height = 0, channels = 0;
        uint8_t *const logo = stbi_load("romfs:/logo.png", &width, &height, &channels, 3);
        if (logo)
            out.picture(logo, width, height, { MARGIN, 34, 52, 52 }, 12);
        stbi_image_free(logo);
        out.text({ MARGIN + (logo ? 70.f : 0.f), 34, 600, 52 }, "Installer", 32, INK, -1, true);
        out.round(CARD, 22, TILE);
        out.round(LIST, 22, TILE);
    }

    void draw() {
        const Box all{ 0, 0, PAGE_WIDTH, PAGE_HEIGHT };
        const bool working = !view.result, page_changed = m_dirty;
        if (m_dirty) {
            m_dirty = false;
            draw_page();
        }
        // What moves by itself: the bar, or a light that wanders over it while there's no percentage
        const int percent = m_progress;
        const auto now = Clock::now();
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now - m_start).count();
        if (percent < m_bar)
            m_bar = 0;
        m_bar += std::min((percent - m_bar) * .3f + .05f, percent - m_bar);
        const bool moving = working && !view.question && (percent == 0 || m_bar < percent);
        if (!page_changed && !moving && (!working || view.question || (seconds == m_seconds && percent == m_percent)))
            return;
        m_seconds = seconds;
        m_percent = percent;

        uint32_t stride = 0;
        auto *const pixels = static_cast<uint32_t *>(framebufferBegin(&m_framebuffer, &stride));
        if (!pixels)
            return;
        Canvas out(m_font, pixels, m_width, m_height, stride / 4);
        out.copy(canvas(m_page), page_changed ? all : MOVING);
        if (working && !view.question) {
            const Box bar{ MOVING.x, MOVING.y + 14, MOVING.w - 84, 12 };
            out.round(bar, 6, TRACK);
            if (percent > 0) {
                out.round({ bar.x, bar.y, std::max(bar.h, bar.w * m_bar / 100), bar.h }, 6, ACCENT);
                out.text({ bar.x + bar.w, bar.y - 12, 84, 36 }, std::to_string(percent) + "%", 21, INK, 1, true);
            } else {
                constexpr float period = 1.6f, length = 180;
                const float at = std::fmod(std::chrono::duration<float>(now - m_start).count(), period) / period;
                const float from = bar.x - length + (bar.w + length) * at;
                const float left = std::max(from, bar.x), right = std::min(from + length, bar.x + bar.w);
                if (right - left >= bar.h)
                    out.round({ left, bar.y, right - left, bar.h }, 6, ACCENT);
            }
            out.text({ bar.x, bar.y + 24, bar.w, 28 }, "Elapsed time " + clock_text(seconds), 17, SOFT);
        }
        framebufferEnd(&m_framebuffer);
    }

    void draw_page() {
        m_page = m_background;
        Canvas out = canvas(m_page);
        if (view.count > 1 && view.index && !view.result)
            out.text({ PAGE_WIDTH - MARGIN - 300, 34, 300, 52 }, std::to_string(view.index) + " of " + std::to_string(view.count), 20, SOFT, 1);
        draw_card(out);
        draw_rows(out);
        if (view.question) {
            draw_question(out);
            hints(out, { { "A", "Select" }, { "B", view.question->no } });
        } else if (view.result) {
            hints(out, { { "A", "Continue" } });
        } else {
            out.text({ MARGIN, 656, 800, 64 }, "Leave the console on until the installation is finished.", 18, SOFT);
        }
    }

    void draw_card(Canvas &out) {
        const Box tile{ CARD.x + 28, CARD.y + 45, 96, 96 };
        out.round(tile, 22, TILE_SELECTED);
        if (!view.result) {
            const float width = CARD.x + CARD.w - 28 - CARD_TEXT;
            out.icon(icon_of(view.work), tile.x + 48, tile.y + 48, 54, BLUE);
            out.text({ CARD_TEXT, CARD.y + 24, width, 28 }, caption_of(view.work), 18, SOFT);
            out.text({ CARD_TEXT, CARD.y + 54, width, 40 }, view.name, 26, INK, -1, true);
            return;
        }
        const Row &result = *view.result;
        const float width = CONTINUE.x - 28 - CARD_TEXT;
        const auto lines = out.wrap(result.text, width, 18, 3);
        float y = CARD.y + (CARD.h - 40 - 26 * lines.size()) / 2;
        out.icon(icon_of(result.mark), tile.x + 48, tile.y + 48, 58, color_of(result.mark), 2.2f);
        out.text({ CARD_TEXT, y, width, 36 }, result.name, 27, INK, -1, true);
        y += 40;
        for (const std::string &line : lines) {
            out.text({ CARD_TEXT, y, width, 26 }, line, 18, SOFT);
            y += 26;
        }
        button(out, CONTINUE, view.until ? "Continue (" + std::to_string(std::max(m_left, 0)) + ")" : "Continue", true);
    }

    void draw_rows(Canvas &out) {
        if (view.rows.empty()) {
            out.text(LIST, view.result ? "Nothing was installed." : "What is finished will be listed here.", 18, SOFT, 0);
            return;
        }
        constexpr float left = LIST.x + 28, name_left = left + 46, width = LIST.x + LIST.w - 34 - name_left, line_height = 24;
        struct Lines {
            std::vector<std::string> below;
            std::string beside;
            float height;
        };
        std::vector<Lines> rows;
        m_rows_height = 0;
        for (const Row &row : view.rows) {
            Lines lines{ {}, {}, 46 };
            if ((row.mark == Mark::Done || row.mark == Mark::Info) && out.text_width(row.text, 17) < width * .4f)
                lines.beside = row.text;
            else
                lines.below = out.wrap(row.text, width, 17, 3);
            if (!lines.below.empty())
                lines.height += lines.below.size() * line_height + 4;
            m_rows_height += lines.height;
            rows.push_back(std::move(lines));
        }
        const float most = std::max(0.f, m_rows_height - LIST_VIEW);
        m_scroll = m_follow ? most : std::min(m_scroll, most);
        out.clip(LIST.y + LIST_PADDING, LIST.y + LIST_PADDING + LIST_VIEW);
        float y = LIST.y + LIST_PADDING - m_scroll;
        for (size_t i = 0; i < rows.size(); ++i) {
            const Row &row = view.rows[i];
            const Lines &lines = rows[i];
            const Color color = color_of(row.mark);
            if (y + lines.height > LIST.y && y < LIST.y + LIST.h) {
                if (i)
                    out.round({ name_left, y, width, 1 }, 0, FAINT);
                out.round({ left, y + 9, 28, 28 }, 14, { color.r, color.g, color.b, 40 });
                out.icon(icon_of(row.mark), left + 14, y + 23, 19, color, 2.6f);
                const float beside = lines.beside.empty() ? 0 : out.text_width(lines.beside, 17) + 20;
                out.text({ name_left, y, width - beside, 46 }, row.name, 20, INK);
                out.text({ name_left + width - beside, y, beside, 46 }, lines.beside, 17, SOFT, 1);
                for (size_t line = 0; line < lines.below.size(); ++line)
                    out.text({ name_left, y + 38 + line * line_height, width, line_height }, lines.below[line], 17, SOFT);
            }
            y += lines.height;
        }
        if (most > 0) {
            const float length = std::max(32.f, LIST_VIEW * LIST_VIEW / m_rows_height);
            out.round({ LIST.x + LIST.w - 14, LIST.y + LIST_PADDING + (LIST_VIEW - length) * m_scroll / most, 4, length }, 2, ACCENT);
        }
        out.unclip();
    }

    static constexpr float QUESTION_WIDTH = 680, QUESTION_INSET = 26, QUESTION_LINE = 28;

    Box question_box() {
        const size_t lines = canvas(m_page).wrap(view.question->text, QUESTION_WIDTH - 2 * QUESTION_INSET, 20, 6).size();
        const float height = 84 + lines * QUESTION_LINE + 18 + 56 + QUESTION_INSET;
        return { (PAGE_WIDTH - QUESTION_WIDTH) / 2, (PAGE_HEIGHT - height) / 2, QUESTION_WIDTH, height };
    }

    static std::pair<Box, Box> answer_buttons(const Box &box) {
        const float width = (box.w - 2 * QUESTION_INSET - 12) / 2, y = box.y + box.h - 56 - QUESTION_INSET;
        return { { box.x + QUESTION_INSET, y, width, 56 }, { box.x + QUESTION_INSET + width + 12, y, width, 56 } };
    }

    void draw_question(Canvas &out) {
        const Question &question = *view.question;
        const Box box = question_box();
        const auto [no, yes] = answer_buttons(box);
        out.round({ 0, 0, PAGE_WIDTH, PAGE_HEIGHT }, 0, { 0, 0, 0, 130 });
        out.round({ box.x - 5, box.y - 1, box.w + 10, box.h + 14 }, 26, { 0, 0, 0, 70 });
        out.round(box, 22, POPUP);
        out.text({ box.x + QUESTION_INSET, box.y + 24, box.w - 2 * QUESTION_INSET, 40 }, question.title, 26, INK, -1, true);
        float y = box.y + 76;
        for (const std::string &line : out.wrap(question.text, box.w - 2 * QUESTION_INSET, 20, 6)) {
            out.text({ box.x + QUESTION_INSET, y, box.w - 2 * QUESTION_INSET, QUESTION_LINE }, line, 20, SOFT);
            y += QUESTION_LINE;
        }
        button(out, no, m_left <= 20 ? question.no + " (" + std::to_string(std::max(m_left, 0)) + ")" : question.no, !m_yes);
        button(out, yes, question.yes, m_yes);
    }

    static void button(Canvas &out, const Box &box, const std::string &label, bool selected) {
        out.round(box, 14, selected ? INK : BUTTON);
        out.text({ box.x + 12, box.y, box.w - 24, box.h }, label, 20, selected ? ON_INK : INK, 0, selected);
    }

    static void hints(Canvas &out, std::initializer_list<std::pair<const char *, std::string>> hints) {
        float x = PAGE_WIDTH - MARGIN;
        for (auto hint = std::rbegin(hints); hint != std::rend(hints); ++hint) {
            const float width = out.text_width(hint->second, 18);
            x -= width;
            out.text({ x, 656, width + 1, 64 }, hint->second, 18, SOFT);
            x -= 36;
            out.round({ x, 675, 26, 26 }, 13, INK);
            out.text({ x, 675, 26, 26 }, hint->first, 15, ON_INK, 0, true);
            x -= 26;
        }
    }

    Font m_font;
    Framebuffer m_framebuffer = {};
    int m_width = 0, m_height = 0;
    bool m_open = false;
    std::thread m_thread;
    std::atomic<bool> m_stop = false, m_closing = false;
    std::atomic<int> m_progress = 0;

    std::mutex m_lock; // of the state, its version and the answer
    std::condition_variable m_answered;
    State m_state;
    unsigned m_version = 1;
    std::optional<bool> m_answer;

    // The drawing thread's
    State view;
    unsigned m_shown = 0;
    bool m_dirty = true;
    std::vector<uint32_t> m_background, m_page;
    PadState m_pad = {};
    bool m_yes = true, m_follow = true, m_touching = false, m_dragged = false;
    float m_scroll = 0, m_rows_height = 0, m_touch_y = 0, m_bar = 0;
    std::pair<float, float> m_touch;
    int m_left = 0, m_percent = -1;
    int64_t m_seconds = -1;
    const Clock::time_point m_start = Clock::now();
};

// Text only, for when there's no framebuffer or font
class ConsoleUI final : public InstallerUI {
public:
    ConsoleUI() {
        consoleInit(nullptr);
        printf("=== Vita3K installer ===\n\n");
        consoleUpdate(nullptr);
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&m_pad);
    }

    ~ConsoleUI() override { consoleExit(nullptr); }

    void count(size_t) override {}

    void step(Work work, const std::string &name) override {
        appletMainLoop();
        log_step(work, name);
        m_name = name;
        m_percent = -1;
        printf("%s %s ...\n", caption_of(work), name.c_str());
        consoleUpdate(nullptr);
    }

    void progress(int percent) override {
        appletMainLoop();
        if (percent == m_percent)
            return;
        m_percent = percent;
        printf("\r  %3d%%   ", percent);
        consoleUpdate(nullptr);
    }

    void note(Mark mark, const std::string &text, const std::string &name) override {
        appletMainLoop();
        const std::string &subject = name.empty() ? m_name : name;
        log_note(mark, subject, text);
        printf("%s: %s %s\n", word_of(mark), subject.c_str(), text.c_str());
        consoleUpdate(nullptr);
    }

    bool confirm(const std::string &title, const std::string &text, const std::string &yes, const std::string &no) override {
        printf("\n%s\n%s\n  A = %s   B = %s\n", title.c_str(), text.c_str(), yes.c_str(), no.c_str());
        return wait(HidNpadButton_A, HidNpadButton_B, Clock::now() + ANSWER_TIME);
    }

    void done(Mark, const std::string &title, const std::string &text) override {
        LOG_WARN("[installer] {} {}", title, text);
        printf("\n%s %s\nPress A to continue.\n", title.c_str(), text.c_str());
        wait(HidNpadButton_A | HidNpadButton_Plus, HidNpadButton_B, {});
    }

    bool closing() override { return !appletMainLoop(); }

private:
    bool wait(u64 yes, u64 no, std::optional<Clock::time_point> until) {
        while (appletMainLoop() && (!until || Clock::now() < *until)) {
            padUpdate(&m_pad);
            const u64 down = padGetButtonsDown(&m_pad);
            if (down & yes)
                return true;
            if (down & no)
                return false;
            consoleUpdate(nullptr);
        }
        return false;
    }

    PadState m_pad = {};
    std::string m_name;
    int m_percent = -1;
};

} // namespace

std::unique_ptr<InstallerUI> make_installer_ui() {
    auto page = std::make_unique<PageUI>();
    if (page->ok())
        return page;
    LOG_WARN("Installer: no framebuffer or system font, showing text only.");
    page.reset();
    return std::make_unique<ConsoleUI>();
}
