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

#include <lang/state.h>
#include <overlay/font.h>
#include <overlay/shader_precompile_progress.h>
#include <overlay/types.h>

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace overlay {

namespace {

// A label's text sits on its baseline, a font size below its top: placed by a
// glyph's own box, as the quick menu's hints are (pause_overlay.cpp layout_hints).
void place_by_glyph(label &l, char32_t glyph, float cx, float cy, bool by_width) {
    font *f = l.get_font();
    float ax = 0.f, ay = 0.f;
    const stbtt_aligned_quad q = f->get_char(glyph, ax, ay);
    const float x = by_width ? cx - (q.x0 + q.x1) * 0.5f : cx;
    const float y = cy - f->get_size_px() - (q.y0 + q.y1) * 0.5f;
    const float fx = std::floor(x), fy = std::floor(y);
    l.set_pos(static_cast<int16_t>(fx), static_cast<int16_t>(fy));
    l.horizontal_scroll_offset = fx - x;
    l.vertical_scroll_offset = fy - y;
}

} // namespace

shader_precompile_progress::shader_precompile_progress() {
    visible = true;

    m_bg_dimmer.set_pos(0, 0);
    m_bg_dimmer.set_size(virtual_width, virtual_height);
    m_bg_dimmer.back_color = { 0.f, 0.f, 0.f, 1.f };
    m_bg_dimmer.border_radius = 0;

    m_bg_image.set_pos(0, 0);
    m_bg_image.set_size(virtual_width, virtual_height);

    m_card.back_color = { 0.059f, 0.059f, 0.059f, 0.784f }; // rgba(15,15,15,200)
    m_card.border_radius = k_card_radius;

    m_title_label.fore_color = { 0.863f, 0.863f, 0.863f, 1.f }; // rgb(220,220,220)
    m_title_label.back_color = { 0.f, 0.f, 0.f, 0.f };
    m_title_label.set_font(default_font_name, k_title_font);
    m_title_label.align_text(overlay_element::center);

    m_count_label.fore_color = { 0.627f, 0.627f, 0.627f, 1.f }; // rgb(160,160,160)
    m_count_label.back_color = { 0.f, 0.f, 0.f, 0.f };
    m_count_label.set_font(default_font_name, k_count_font);
    m_count_label.align_text(overlay_element::right);

    m_bar_track.back_color = { 0.235f, 0.235f, 0.235f, 1.f }; // rgb(60,60,60)
    m_bar_track.border_radius = 2;

    m_bar_fill.back_color = { 1.f, 1.f, 1.f, 0.863f }; // rgba(255,255,255,220)
    m_bar_fill.border_radius = 2;

    m_pct_label.fore_color = { 0.549f, 0.549f, 0.549f, 1.f }; // rgb(140,140,140)
    m_pct_label.back_color = { 0.f, 0.f, 0.f, 0.f };
    m_pct_label.set_font(default_font_name, k_pct_font);
    m_pct_label.align_text(overlay_element::center);

    m_hint_pill.back_color = { 0.1f, 0.13f, 0.17f, 0.74f };
    m_hint_pill.border_size = 1;
    m_hint_pill.border_color = { 1.f, 1.f, 1.f, 0.2f };
    m_hold_fill.back_color = { 1.f, 1.f, 1.f, 0.2f };
    for (hint &h : m_hints) {
        h.circle.back_color = { 1.f, 1.f, 1.f, 0.96f };
        h.letter.back_color = { 0.f, 0.f, 0.f, 0.f };
        h.letter.fore_color = { 0.07f, 0.09f, 0.12f, 1.f };
        h.letter.set_font(default_font_name, 9, true);
        h.letter.align_text(overlay_element::left);
        h.caption.back_color = { 0.f, 0.f, 0.f, 0.f };
        h.caption.fore_color = { 1.f, 1.f, 1.f, 0.92f };
        h.caption.set_font(default_font_name, 10, false);
        h.caption.align_text(overlay_element::left);
    }

    layout();
}

void shader_precompile_progress::show_choices() {
    m_choices = true;
    m_hints[0].letter.set_text("A");
    m_hints[0].caption.set_text(lang::get(lang::str::hold_to_play_now));
    m_hints[1].letter.set_text("B");
    m_hints[1].caption.set_text(lang::get(lang::str::hold_to_go_back));
    layout_hint();
}

void shader_precompile_progress::set_hold(int choice, float fraction) {
    m_hold_choice = choice;
    m_hold_fraction = std::clamp(fraction, 0.f, 1.f);
    if (m_hold_choice < 1 || m_hold_choice > 2)
        return;
    const hint &h = m_hints[m_hold_choice - 1];
    constexpr uint16_t inset = 3;
    const uint16_t fill_h = m_hint_pill.h - inset * 2;
    const uint16_t width = static_cast<uint16_t>((h.right - h.left) * m_hold_fraction);
    m_hold_fill.set_pos(h.left, static_cast<int16_t>(m_hint_pill.y + inset));
    m_hold_fill.set_size(std::max<uint16_t>(width, fill_h), fill_h);
    m_hold_fill.border_radius = fill_h / 2;
}

// As the quick menu's hints, at its place: each a white disc with its button's letter,
// then the action, on a glass pill whose right edge is 30 from the screen's.
void shader_precompile_progress::layout_hint() {
    constexpr int16_t d = 20, gap = 7, between = 20, pad = 14;
    constexpr uint16_t pill_h = 34;
    const int16_t right = static_cast<int16_t>(virtual_width - 30);
    const int16_t cy = static_cast<int16_t>(virtual_height - 36);
    uint16_t widths[2] = {};
    int total = 0;
    for (int i = 0; i < 2; ++i) {
        uint16_t caption_h = 0;
        m_hints[i].caption.measure_text(widths[i], caption_h, true);
        total += d + gap + widths[i] + (i ? between : 0);
    }
    int x = right - total - pad;
    m_hint_pill.set_pos(static_cast<int16_t>(x - pad), static_cast<int16_t>(cy - pill_h / 2));
    m_hint_pill.set_size(static_cast<uint16_t>(total + pad * 2), pill_h);
    m_hint_pill.border_radius = pill_h / 2;
    for (int i = 0; i < 2; ++i) {
        hint &h = m_hints[i];
        if (i)
            x += between;
        // Its part of the pill, for the fill as it is held: from the pill's end or half
        // way to the other hint.
        h.left = static_cast<int16_t>(i == 0 ? m_hint_pill.x + 3 : x - between / 2);
        h.circle.set_pos(static_cast<int16_t>(x), static_cast<int16_t>(cy - d / 2));
        h.circle.set_size(d, d);
        h.letter.set_size(d + 8, d + 8);
        place_by_glyph(h.letter, i == 0 ? U'A' : U'B', x + d * 0.5f, cy, true);
        x += d + gap;
        h.caption.set_size(static_cast<uint16_t>(widths[i] + 4), 26);
        place_by_glyph(h.caption, U'H', static_cast<float>(x), cy, false);
        x += widths[i];
        h.right = static_cast<int16_t>(i == 1 ? m_hint_pill.x + m_hint_pill.w - 3 : x + between / 2);
    }
}

void shader_precompile_progress::set_progress(int done, int total) {
    set_progress(done, total, total > 0 ? static_cast<float>(done) / total : 0.f);
}

void shader_precompile_progress::set_progress(int done, int total, float fraction) {
    m_done = done;
    m_total = total;
    m_fraction = std::clamp(fraction, 0.f, 1.f);
    m_shown = true;

    m_title_label.set_text(lang::get(lang::str::compiling_shaders));
    m_title_label.auto_resize();

    m_count_label.set_text(total > 0 ? fmt::format("{} / {}", done, total) : std::string());
    m_count_label.auto_resize();

    m_pct_label.set_text(fmt::format("{}%", static_cast<int>(m_fraction * 100.f)));
    m_pct_label.auto_resize();

    layout();
}

void shader_precompile_progress::set_background_only() {
    m_background_only = true;
    m_done = 0;
    m_total = 0;
    m_fraction = 0.f;
    m_shown = false;
}

void shader_precompile_progress::set_background_image(std::unique_ptr<image_info> img) {
    m_bg_data = std::move(img);
    if (m_bg_data) {
        m_bg_image.set_raw_image(m_bg_data.get());
        m_bg_dimmer.back_color = { 0.f, 0.f, 0.f, 0.f };
    } else {
        m_bg_image.clear_image();
        m_bg_dimmer.back_color = { 0.f, 0.f, 0.f, 1.f };
    }
}

void shader_precompile_progress::layout() {
    if (!m_shown)
        return;

    const uint16_t card_w = virtual_width * 5 / 8;
    const int16_t card_x = static_cast<int16_t>((virtual_width - card_w) / 2);
    const int16_t card_y = static_cast<int16_t>((virtual_height - k_card_h) / 2);

    m_card.set_pos(card_x, card_y);
    m_card.set_size(card_w, k_card_h);

    const int16_t text_x = static_cast<int16_t>(card_x + k_text_margin);
    const int16_t text_y = static_cast<int16_t>(card_y + 12);
    const uint16_t text_area_w = card_w - k_text_margin * 2;
    m_title_label.set_pos(text_x, text_y);
    m_title_label.set_size(text_area_w, 22);

    const uint16_t count_w = m_count_label.w > 0 ? m_count_label.w : 60;
    const int16_t count_x = static_cast<int16_t>(card_x + card_w - k_text_margin - count_w);
    m_count_label.set_pos(count_x, text_y);
    m_count_label.set_size(count_w, 22);

    const int16_t bar_x = static_cast<int16_t>(card_x + k_text_margin);
    const int16_t bar_y = static_cast<int16_t>(card_y + 46);
    const uint16_t bar_w = text_area_w;

    m_bar_track.set_pos(bar_x, bar_y);
    m_bar_track.set_size(bar_w, k_bar_h);

    if (m_fraction > 0.f) {
        const uint16_t fill_w = static_cast<uint16_t>(bar_w * m_fraction);
        m_bar_fill.set_pos(bar_x, bar_y);
        m_bar_fill.set_size(fill_w > 0 ? fill_w : 1, k_bar_h);
    } else {
        m_bar_fill.set_pos(bar_x, bar_y);
        m_bar_fill.set_size(0, k_bar_h);
    }

    const int16_t pct_y = static_cast<int16_t>(bar_y + 10);
    const uint16_t pct_w = m_pct_label.w > 0 ? m_pct_label.w : 40;
    const int16_t pct_x = static_cast<int16_t>(bar_x + (bar_w - pct_w) / 2);
    m_pct_label.set_pos(pct_x, pct_y);
    m_pct_label.set_size(pct_w, 18);
}

compiled_resource shader_precompile_progress::get_compiled() {
    compiled_resource result;

    if (!visible)
        return result;

    if (m_bg_data) {
        result.add(m_bg_image.get_compiled());
    }

    if (m_background_only || !m_shown)
        return result;

    if (!m_bg_data) {
        result.add(m_bg_dimmer.get_compiled());
    }

    result.add(m_card.get_compiled());

    result.add(m_title_label.get_compiled());

    result.add(m_count_label.get_compiled());

    result.add(m_bar_track.get_compiled());
    if (m_fraction > 0.f)
        result.add(m_bar_fill.get_compiled());

    result.add(m_pct_label.get_compiled());

    if (m_choices) {
        compiled_resource &pill = m_hint_pill.get_compiled();
        if (!pill.draw_commands.empty() && pill.draw_commands.front().config.active_effect == compiled_resource::effect_type::sdf) {
            auto &sdf = pill.draw_commands.front().config.effect.sdf;
            sdf.btn_gloss_height = 0.5f;
            sdf.btn_gloss_opacity = 0.12f;
            sdf.btn_gloss_bottom_opacity = 0.f;
        }
        result.add(pill);
        if (m_hold_choice >= 1 && m_hold_choice <= 2 && m_hold_fraction > 0.f)
            result.add(m_hold_fill.get_compiled());
        for (hint &h : m_hints) {
            result.add(h.circle.get_compiled());
            // The letter where it was placed: the shader otherwise snaps text to whole
            // pixels, which undoes its centring in the disc.
            compiled_resource &letter = h.letter.get_compiled();
            for (auto &command : letter.draw_commands)
                command.config.disable_vertex_snap = true;
            result.add(letter);
            result.add(h.caption.get_compiled());
        }
    }

    return result;
}

} // namespace overlay
