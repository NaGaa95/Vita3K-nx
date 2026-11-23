#ifdef __SWITCH__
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
#include <overlay/pause_overlay.h>
#include <overlay/types.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace overlay {

namespace {
constexpr color4f k_text = { 0.86f, 0.86f, 0.86f, 1.f };
constexpr color4f k_text_dim = { 0.627f, 0.627f, 0.627f, 1.f };
constexpr color4f k_text_disabled = { 0.42f, 0.42f, 0.42f, 1.f };
constexpr color4f k_value = { 1.f, 0.84f, 0.47f, 1.f };
constexpr color4f k_transparent = { 0.f, 0.f, 0.f, 0.f };
constexpr int16_t k_toggle_w = 36;
} // namespace

void pause_overlay::toggle_indicator::set(int16_t right, int16_t center, bool enabled, bool dimmed) {
    constexpr int16_t height = 20, inset = 3, knob_size = height - 2 * inset;
    const int16_t left = right - k_toggle_w;
    const int16_t top = center - height / 2;
    track.set_pos(left, top);
    track.set_size(k_toggle_w, height);
    track.border_radius = height / 2;
    track.back_color = enabled
        ? color4f{ 0.29f, 0.61f, 0.87f, dimmed ? 0.45f : 1.f }
        : color4f{ 0.23f, 0.27f, 0.32f, 1.f };
    knob.set_pos(enabled ? right - inset - knob_size : left + inset, top + inset);
    knob.set_size(knob_size, knob_size);
    knob.border_radius = knob_size / 2;
    knob.back_color = dimmed ? k_text_disabled : color4f{ 0.96f, 0.98f, 1.f, 1.f };
    track.refresh();
    knob.refresh();
}

void pause_overlay::toggle_indicator::draw(compiled_resource &result) {
    result.add(track.get_compiled());
    result.add(knob.get_compiled());
}

pause_overlay::pause_overlay() {
    visible = true;

    m_bg_dimmer.set_pos(0, 0);
    m_bg_dimmer.set_size(virtual_width, virtual_height);
    m_bg_dimmer.back_color = { 0.f, 0.f, 0.f, 0.5f };
    m_bg_dimmer.border_radius = 0;

    m_card.back_color = { 0.059f, 0.059f, 0.059f, 0.667f };
    m_card.border_radius = k_card_radius;

    m_selection.back_color = { 0.20f, 0.42f, 0.62f, 0.92f };
    m_selection.border_radius = 5;

    m_title_label.fore_color = { 0.863f, 0.863f, 0.863f, 1.f };
    m_title_label.back_color = k_transparent;
    m_title_label.set_font(default_font_name, 16);
    m_title_label.set_text(lang::get(lang::str::emulation_paused));
    m_title_label.align_text(overlay_element::center);

    m_subtitle_label.fore_color = k_text_dim;
    m_subtitle_label.back_color = k_transparent;
    m_subtitle_label.set_font(default_font_name, 12);
    m_subtitle_label.set_text(lang::get(lang::str::press_ps_to_continue));
    m_subtitle_label.align_text(overlay_element::center);

    constexpr std::array<const char *, k_menu_entries> menu_text = {
        "Resume Game",
#ifdef __SWITCH2__
        "CPU Boost",
#endif
        "Frame generation",
        "Virtual mouse",
#ifdef __SWITCH2__
        "GameShare player",
#endif
        "Trophies",
        "Cheats",
        "Settings",
        "Return to launcher",
        "Exit emulator",
    };
    for (size_t i = 0; i < m_menu_slots.size(); ++i) {
        auto &entry = m_menu_slots[i];
        entry.name.fore_color = k_text;
        entry.name.back_color = k_transparent;
        entry.name.set_font(default_font_name, 14);
        entry.name.set_text(menu_text[i]);
        entry.value.fore_color = k_text_dim;
        entry.value.back_color = k_transparent;
        entry.value.set_font(default_font_name, 12);
        entry.value.align_text(overlay_element::right);
    }
    update_frame_generation(false, false);
    update_virtual_mouse(0);
#ifdef __SWITCH2__
    m_menu_slots[QUICK_MENU_CPU_BOOST].toggle = false;
    m_menu_slots[QUICK_MENU_GAMESHARE].name.fore_color = k_text_disabled;
#endif

    for (auto &slot : m_list_slots) {
        slot.highlight.back_color = { 0.20f, 0.42f, 0.62f, 0.92f };
        slot.highlight.border_radius = 5;
        slot.icon.back_color = k_transparent;
        slot.primary.back_color = k_transparent;
        slot.primary.fore_color = k_text;
        slot.primary.set_font(default_font_name, 15);
        slot.secondary.back_color = k_transparent;
        slot.secondary.fore_color = k_text_dim;
        slot.secondary.set_font(default_font_name, 11);
        slot.value.back_color = k_transparent;
        slot.value.fore_color = k_value;
        slot.value.set_font(default_font_name, 14);
        slot.value.align_text(overlay_element::right);
    }

    m_list_empty_label.back_color = k_transparent;
    m_list_empty_label.fore_color = k_text_dim;
    m_list_empty_label.set_font(default_font_name, 14);
    m_list_empty_label.align_text(overlay_element::center);

    m_list_status.back_color = k_transparent;
    m_list_status.fore_color = k_text;
    m_list_status.set_font(default_font_name, 14);
    m_list_status.align_text(overlay_element::right);

    m_scroll_track.back_color = { 0.16f, 0.17f, 0.21f, 0.85f };
    m_scroll_track.border_radius = 2;
    m_scroll_thumb.back_color = { 0.45f, 0.78f, 1.f, 0.9f };
    m_scroll_thumb.border_radius = 2;

    layout();
}

void pause_overlay::layout() {
    if (m_list_mode) {
        layout_list();
        return;
    }

    const uint16_t card_w = m_switch_menu ? k_menu_card_w : k_card_w;
    const uint16_t card_h = m_switch_menu ? k_menu_card_h : k_card_h;
    const int16_t card_x = static_cast<int16_t>((virtual_width - card_w) / 2);
    const int16_t card_y = static_cast<int16_t>((virtual_height - card_h) / 2);

    m_card.set_pos(card_x, card_y);
    m_card.set_size(card_w, card_h);

    m_title_label.set_pos(card_x, static_cast<int16_t>(card_y + (m_switch_menu ? 12 : 10)));
    m_title_label.set_size(card_w, 26);

    if (!m_switch_menu) {
        m_subtitle_label.set_pos(card_x, static_cast<int16_t>(card_y + 38));
        m_subtitle_label.set_size(card_w, 22);
        return;
    }

    constexpr int16_t first_item_y = k_menu_first_item_y;
    constexpr int16_t item_stride = k_menu_item_stride;
    m_selection.set_pos(static_cast<int16_t>(card_x + 24),
        static_cast<int16_t>(card_y + first_item_y + m_selected * item_stride));
    m_selection.set_size(static_cast<uint16_t>(card_w - 48), 32);
    const int16_t left = card_x + 38;
    const int16_t right = card_x + card_w - 38;
    for (size_t i = 0; i < m_menu_slots.size(); ++i) {
        auto &entry = m_menu_slots[i];
        const int16_t y = card_y + first_item_y + static_cast<int16_t>(i) * item_stride;
        entry.name.set_pos(left, y + 3);
        entry.name.set_size((right - left) * 3 / 5, 26);
        entry.value.set_pos(left, y + 5);
        entry.value.set_size(right - left - (entry.toggle ? k_toggle_w + 10 : 0), 24);
        if (entry.toggle)
            entry.indicator.set(right, y + 16, *entry.toggle);
    }
}

int pause_overlay::scrolled_top(int selected, int top) const {
    const int count = static_cast<int>(m_list_rows.size());
    if (count <= 0)
        return 0;
    if (selected < top)
        top = selected;
    if (selected >= top + k_list_visible_rows)
        top = selected - k_list_visible_rows + 1;
    return std::clamp(top, 0, std::max(0, count - k_list_visible_rows));
}

void pause_overlay::clamp_list_scroll() {
    const int count = static_cast<int>(m_list_rows.size());
    if (count <= 0) {
        m_list_selected = 0;
        m_list_top = 0;
        return;
    }
    m_list_selected = std::clamp(m_list_selected, 0, count - 1);
    m_list_top = scrolled_top(m_list_selected, m_list_top);
}

const image_info *pause_overlay::cached_icon(const std::string &path) const {
    const auto entry = m_icon_cache.find(path);
    return entry == m_icon_cache.end() ? nullptr : entry->second.get();
}

void pause_overlay::preload_icons(const std::vector<list_row> &rows, int top) {
    const int count = static_cast<int>(rows.size());
    for (int i = 0; i < k_list_visible_rows; ++i) {
        const int index = top + i;
        if (index < 0 || index >= count)
            continue;
        const std::string &path = rows[static_cast<size_t>(index)].icon_path;
        if (path.empty() || m_icon_cache.contains(path))
            continue;
        if (m_icon_cache.size() >= k_icon_cache_max)
            return;

        // A trophy conf directory can be missing an individual TROPnnn.PNG. Cache
        // the failure too so a broken path is not re-read on every scroll step.
        auto image = std::make_unique<image_info>(path);
        if (!image->get_data() || image->w <= 0)
            image.reset();
        m_icon_cache.emplace(path, std::move(image));
    }
}

void pause_overlay::layout_list() {
    constexpr int16_t card_x = static_cast<int16_t>((virtual_width - k_list_card_w) / 2);
    constexpr int16_t card_y = static_cast<int16_t>((virtual_height - k_list_card_h) / 2);
    constexpr int16_t first_row_y = card_y + 52;
    constexpr uint16_t row_w = k_list_card_w - 40;

    m_card.set_pos(card_x, card_y);
    m_card.set_size(k_list_card_w, k_list_card_h);

    m_title_label.set_pos(card_x, static_cast<int16_t>(card_y + 14));
    m_title_label.set_size(k_list_card_w, 26);

    m_list_empty_label.set_pos(card_x, static_cast<int16_t>(card_y + k_list_card_h / 2 - 12));
    m_list_empty_label.set_size(k_list_card_w, 26);

    // Right-aligned on the title row; the title is centred and short, so the two do not meet.
    m_list_status.set_pos(card_x, static_cast<int16_t>(card_y + 18));
    m_list_status.set_size(static_cast<uint16_t>(k_list_card_w - 24), 22);

    const int count = static_cast<int>(m_list_rows.size());
    const bool scrollable = count > k_list_visible_rows;
    const uint16_t content_w = static_cast<uint16_t>(scrollable ? row_w - 14 : row_w);

    for (int i = 0; i < k_list_visible_rows; ++i) {
        auto &slot = m_list_slots[static_cast<size_t>(i)];
        const int16_t row_y = static_cast<int16_t>(first_row_y + i * k_list_row_h);

        slot.highlight.set_pos(static_cast<int16_t>(card_x + 20), row_y);
        slot.highlight.set_size(content_w, k_list_row_h - 6);

        const bool has_icon = (m_list_top + i) < count
            && !m_list_rows[static_cast<size_t>(m_list_top + i)].icon_path.empty();
        // Both offsets are relative to the highlight, which starts at card_x + 20.
        const uint16_t text_inset = has_icon ? 72 : 14;
        const int16_t text_x = static_cast<int16_t>(card_x + 20 + text_inset);
        const uint16_t text_w = static_cast<uint16_t>(content_w - text_inset - 12);

        slot.icon.set_pos(static_cast<int16_t>(card_x + 30), static_cast<int16_t>(row_y + 4));
        slot.icon.set_size(58, 58);

        slot.primary.set_pos(text_x, static_cast<int16_t>(row_y + 10));
        slot.primary.set_size(static_cast<uint16_t>(text_w * 2 / 3), 22);
        slot.secondary.set_pos(text_x, static_cast<int16_t>(row_y + 36));
        slot.secondary.set_size(text_w, 20);
        slot.value.set_pos(text_x, static_cast<int16_t>(row_y + 12));
        slot.value.set_size(text_w, 22);
    }

    const int16_t track_x = static_cast<int16_t>(card_x + k_list_card_w - 30);
    m_scroll_track.set_pos(track_x, first_row_y);
    m_scroll_track.set_size(4, k_list_visible_rows * k_list_row_h - 6);
    if (scrollable) {
        const int track_h = k_list_visible_rows * k_list_row_h - 6;
        const int thumb_h = std::max(24, track_h * k_list_visible_rows / count);
        const int span = std::max(1, count - k_list_visible_rows);
        m_scroll_thumb.set_pos(track_x,
            static_cast<int16_t>(first_row_y + (track_h - thumb_h) * m_list_top / span));
        m_scroll_thumb.set_size(4, static_cast<uint16_t>(thumb_h));
    }
}

// Pushes the currently scrolled window of rows into the fixed slot pool. The
// slots (and their image_info objects) are reused rather than recreated so the
// overlay renderers' texture cache, which is keyed on the image_info address and
// only cleared at teardown, stays bounded.
void pause_overlay::rebuild_list_slots() {
    const int count = static_cast<int>(m_list_rows.size());

    for (int i = 0; i < k_list_visible_rows; ++i) {
        auto &slot = m_list_slots[static_cast<size_t>(i)];
        const int index = m_list_top + i;
        if (index >= count) {
            slot.primary.set_text("");
            slot.secondary.set_text("");
            slot.value.set_text("");
            slot.icon.clear_image();
            slot.icon_bound = false;
            continue;
        }

        const list_row &row = m_list_rows[static_cast<size_t>(index)];
        const bool current = index == m_list_selected;
        slot.primary.set_text(row.primary);
        slot.primary.fore_color = row.dimmed ? k_text_disabled : (current ? k_value : k_text);
        slot.secondary.set_text(row.secondary);
        slot.secondary.fore_color = row.dimmed ? k_text_disabled : k_text_dim;
        slot.value.set_text(row.value);
        slot.value.fore_color = row.dimmed ? k_text_disabled : k_value;
        if (row.toggle) {
            const int16_t right = slot.highlight.x + slot.highlight.w - 14;
            slot.indicator.set(right, slot.highlight.y + slot.highlight.h / 2, *row.toggle, row.dimmed);
        }

        const image_info *icon = row.icon_path.empty() ? nullptr : cached_icon(row.icon_path);
        slot.icon_bound = icon != nullptr;
        if (icon)
            slot.icon.set_raw_image(icon);
        else
            slot.icon.clear_image();
    }
}

void pause_overlay::refresh_elements() {
    m_card.refresh();
    m_selection.refresh();
    m_title_label.refresh();
    m_subtitle_label.refresh();
    for (auto &entry : m_menu_slots) {
        entry.name.refresh();
        entry.value.refresh();
    }
    if (!m_list_mode)
        return;
    m_list_empty_label.refresh();
    m_list_status.refresh();
    m_scroll_track.refresh();
    m_scroll_thumb.refresh();
    for (auto &slot : m_list_slots) {
        slot.highlight.refresh();
        slot.icon.refresh();
        slot.primary.refresh();
        slot.secondary.refresh();
        slot.value.refresh();
    }
}

void pause_overlay::update_frame_generation(bool available, bool enabled) {
    auto &entry = m_menu_slots[QUICK_MENU_FRAME_GEN];
    entry.toggle = available ? std::optional{ enabled } : std::nullopt;
    entry.name.fore_color = available ? k_text : k_text_disabled;
    entry.value.set_text(available ? "" : "Unavailable");
}

void pause_overlay::update_virtual_mouse(int mode) {
    auto &entry = m_menu_slots[QUICK_MENU_VIRTUAL_MOUSE];
    entry.toggle = mode != 0;
#ifdef __SWITCH2__
    entry.value.set_text(mode == 2 ? "Joy-Con mouse" : mode == 1 ? "Joystick" : "");
#endif
}

void pause_overlay::set_switch_menu(bool enabled, int selected,
    bool lsfg_available, bool lsfg_enabled, int virtual_mouse) {
    {
        std::lock_guard lock(m_mutex);
        m_switch_menu = enabled;
        m_list_mode = false;
        m_list_rows.clear();
        m_selected = std::clamp(selected, 0, k_menu_entries - 1);
        if (m_switch_menu) {
            m_title_label.set_text("Vita3K quick menu");
            update_frame_generation(lsfg_available, lsfg_enabled);
            update_virtual_mouse(virtual_mouse);
        } else {
            m_title_label.set_text(lang::get(lang::str::emulation_paused));
            m_subtitle_label.set_text(lang::get(lang::str::press_ps_to_continue));
        }
        layout();
        refresh_elements();
    }
    overlay::refresh();
}

void pause_overlay::set_switch_menu_lsfg(bool available, bool enabled) {
    {
        std::lock_guard lock(m_mutex);
        update_frame_generation(available, enabled);
        layout();
        refresh_elements();
    }
    overlay::refresh();
}

#ifdef __SWITCH2__
void pause_overlay::set_switch_menu_cpu_boost(bool enabled) {
    {
        std::lock_guard lock(m_mutex);
        auto &entry = m_menu_slots[QUICK_MENU_CPU_BOOST];
        if (entry.toggle == enabled)
            return;

        entry.toggle = enabled;
        layout();
    }
    overlay::refresh();
}
#endif

#ifdef __SWITCH2__
void pause_overlay::set_switch_menu_gameshare(bool active, bool guest_only) {
    {
        std::lock_guard lock(m_mutex);
        auto &entry = m_menu_slots[QUICK_MENU_GAMESHARE];
        entry.name.fore_color = active ? k_text : k_text_disabled;
        entry.name.refresh();
        entry.value.set_text(active ? (guest_only ? "Guest only" : "Shared") : "");
        layout();
        entry.value.refresh();
    }
    overlay::refresh();
}
#endif

void pause_overlay::set_switch_menu_virtual_mouse(int mode) {
    {
        std::lock_guard lock(m_mutex);
        update_virtual_mouse(mode);
        layout();
        m_menu_slots[QUICK_MENU_VIRTUAL_MOUSE].value.refresh();
    }
    overlay::refresh();
}

void pause_overlay::set_switch_menu_cheats(bool available) {
    {
        std::lock_guard lock(m_mutex);
        auto &name = m_menu_slots[QUICK_MENU_CHEATS].name;
        name.fore_color = available ? k_text : k_text_disabled;
        name.refresh();
    }
    overlay::refresh();
}

void pause_overlay::set_switch_menu_selection(int selected) {
    {
        std::lock_guard lock(m_mutex);
        if (!m_switch_menu || m_list_mode)
            return;
        const int next = std::clamp(selected, 0, k_menu_entries - 1);
        if (next == m_selected)
            return;
        m_selected = next;
        layout();
        m_selection.refresh();
    }
    overlay::refresh();
}

void pause_overlay::set_list(const std::string &title, std::vector<list_row> rows, int selected) {
    // m_list_* and m_icon_cache are written only from the frontend thread, so
    // the scroll window can be resolved and its icons decoded here. Reading the
    // SD card under m_mutex would stall the render thread in get_compiled().
    const int count = static_cast<int>(rows.size());
    const int wanted = count > 0 ? std::clamp(selected, 0, count - 1) : 0;
    const int top = std::clamp(std::max(0, wanted - k_list_visible_rows + 1),
        0, std::max(0, count - k_list_visible_rows));
    preload_icons(rows, top);
    {
        std::lock_guard lock(m_mutex);
        m_list_mode = true;
        m_switch_menu = true;
        m_list_rows = std::move(rows);
        m_list_selected = wanted;
        m_list_top = top;
        clamp_list_scroll();
        m_title_label.set_text(title);
        m_list_empty_label.set_text("Nothing to show here");
        // A screen that wants a status sets it after this call.
        m_list_status_text.clear();
        m_list_status.set_text("");
        layout();
        rebuild_list_slots();
        refresh_elements();
    }
    overlay::refresh();
}

void pause_overlay::set_list_status(const std::string &text) {
    {
        std::lock_guard lock(m_mutex);
        if (m_list_status_text == text)
            return;
        m_list_status_text = text;
        m_list_status.set_text(text);
        m_list_status.refresh();
    }
    overlay::refresh();
}

void pause_overlay::set_list_selection(int selected) {
    if (!m_list_mode)
        return;
    // Same reasoning as set_list: decode the newly exposed icons before locking.
    const int count = static_cast<int>(m_list_rows.size());
    if (count > 0)
        preload_icons(m_list_rows, scrolled_top(std::clamp(selected, 0, count - 1), m_list_top));
    {
        std::lock_guard lock(m_mutex);
        const int previous_top = m_list_top;
        const int previous = m_list_selected;
        m_list_selected = selected;
        clamp_list_scroll();
        if (m_list_selected == previous && m_list_top == previous_top)
            return;
        layout();
        rebuild_list_slots();
        refresh_elements();
    }
    overlay::refresh();
}

void pause_overlay::close_list() {
    {
        std::lock_guard lock(m_mutex);
        if (!m_list_mode)
            return;
        m_list_mode = false;
        m_list_rows.clear();
        for (auto &slot : m_list_slots) {
            slot.icon.clear_image();
            slot.icon_bound = false;
        }
        m_title_label.set_text("Vita3K quick menu");
        layout();
        refresh_elements();
    }
    overlay::refresh();
}

compiled_resource pause_overlay::get_compiled() {
    std::lock_guard lock(m_mutex);
    compiled_resource result;

    if (!visible)
        return result;

    result.add(m_bg_dimmer.get_compiled());
    result.add(m_card.get_compiled());
    result.add(m_title_label.get_compiled());

    if (m_list_mode) {
        if (!m_list_status_text.empty())
            result.add(m_list_status.get_compiled());
        const int count = static_cast<int>(m_list_rows.size());
        if (count == 0) {
            result.add(m_list_empty_label.get_compiled());
        } else {
            for (int i = 0; i < k_list_visible_rows; ++i) {
                const int index = m_list_top + i;
                if (index >= count)
                    break;
                auto &slot = m_list_slots[static_cast<size_t>(i)];
                if (index == m_list_selected)
                    result.add(slot.highlight.get_compiled());
                if (slot.icon_bound)
                    result.add(slot.icon.get_compiled());
                result.add(slot.primary.get_compiled());
                const auto &row = m_list_rows[static_cast<size_t>(index)];
                if (!row.secondary.empty())
                    result.add(slot.secondary.get_compiled());
                if (!row.value.empty())
                    result.add(slot.value.get_compiled());
                if (row.toggle)
                    slot.indicator.draw(result);
            }
            if (count > k_list_visible_rows) {
                result.add(m_scroll_track.get_compiled());
                result.add(m_scroll_thumb.get_compiled());
            }
        }
    } else if (m_switch_menu) {
        result.add(m_selection.get_compiled());
        for (auto &entry : m_menu_slots) {
            result.add(entry.name.get_compiled());
            result.add(entry.value.get_compiled());
            if (entry.toggle)
                entry.indicator.draw(result);
        }
    } else {
        result.add(m_subtitle_label.get_compiled());
    }

    return result;
}

} // namespace overlay

#else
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

#include <overlay/pause_overlay.h>

#include <lang/state.h>
#include <overlay/types.h>
#include <util/log.h>
#include <util/system.h>

#include <algorithm>
#include <cmath>

namespace overlay {

namespace {
constexpr const char *k_pause_overlay_font = "ltn.pvf";
}

pause_overlay::pause_overlay(app::AppSessionController &session_controller)
    : m_session_controller(session_controller) {
    visible = true;

    m_bg_dimmer.set_pos(0, 0);
    m_bg_dimmer.set_size(virtual_width, virtual_height);
    m_bg_dimmer.back_color = k_color_bg_dim;
    m_bg_dimmer.border_radius = 0;

    m_card.back_color = k_color_card_bg;
    m_card.border_radius = k_card_radius;

    const auto &active_app_title = m_session_controller.get_active_app_title();
    m_title.set_text(active_app_title.empty() ? "" : active_app_title);
    m_title.set_font(k_pause_overlay_font, k_title_font_size, true);
    m_title.align_text(overlay_element::center);
    m_title.fore_color = k_color_text;
    m_title.back_color = { 0.f, 0.f, 0.f, 0.f };

    pause_overlay_button resume_button;
    resume_button.bg.back_color = k_color_btn_normal;
    resume_button.bg.border_radius = k_button_radius;
    resume_button.bg.border_color = { 0.f, 0.f, 0.f, 0.f };
    resume_button.text.set_text(lang::get(lang::str::resume));
    resume_button.text.set_font(k_pause_overlay_font, k_font_size, true);
    resume_button.text.align_text(overlay_element::center);
    resume_button.text.fore_color = k_color_text;
    resume_button.text.back_color = { 0.f, 0.f, 0.f, 0.f };
    resume_button.value = PAUSE_BUTTON_RESUME;
    m_buttons.push_back(std::move(resume_button));

    pause_overlay_button exit_button;
    exit_button.bg.back_color = k_color_btn_normal;
    exit_button.bg.border_radius = k_button_radius;
    exit_button.bg.border_color = { 0.f, 0.f, 0.f, 0.f };
    exit_button.text.set_text(lang::get(lang::str::exit));
    exit_button.text.set_font(k_pause_overlay_font, k_font_size, true);
    exit_button.text.align_text(overlay_element::center);
    exit_button.text.fore_color = k_color_text;
    exit_button.text.back_color = { 0.f, 0.f, 0.f, 0.f };
    exit_button.value = PAUSE_BUTTON_EXIT;
    m_buttons.push_back(std::move(exit_button));

    layout();
}

void pause_overlay::layout() {
    const int16_t card_x = static_cast<int16_t>((virtual_width - k_card_w) / 2);
    const int16_t card_y = static_cast<int16_t>((virtual_height - k_card_h) / 2);

    m_card.set_pos(card_x, card_y);
    m_card.set_size(k_card_w, k_card_h);

    // Place the title right above the card
    m_title.set_pos(static_cast<int16_t>(0),
        static_cast<int16_t>(card_y - k_title_font_size - 15));
    m_title.set_size(virtual_width, k_title_font_size + 4);

    const int16_t button_x = static_cast<int16_t>(card_x + (k_card_w - k_button_w) / 2);
    const uint16_t total_buttons_h = static_cast<uint16_t>(m_buttons.size() * k_button_h
        + (m_buttons.size() > 1 ? (m_buttons.size() - 1) * k_button_gap : 0));
    int16_t button_y = static_cast<int16_t>(card_y + (k_card_h - total_buttons_h) / 2);

    for (auto &button : m_buttons) {
        button.bg.set_pos(button_x, button_y);
        button.bg.set_size(k_button_w, k_button_h);

        button.text.set_pos(button_x,
            static_cast<int16_t>(button_y + (k_button_h - k_font_size) / 2 + k_text_voffset));
        button.text.set_size(k_button_w, k_font_size);

        button_y = static_cast<int16_t>(button_y + k_button_h + k_button_gap);
    }

    if (!m_buttons.empty()) {
        m_selected_button = (pause_overlay_button_value)std::clamp(static_cast<int>(m_selected_button), 0,
            static_cast<int>(m_buttons.size()) - 1);
    }
}

bool pause_overlay::poll_dialog(DialogState &dialog, int date_format, int sys_button) {
    static_cast<void>(dialog);
    static_cast<void>(date_format);

    m_sys_button = sys_button;
    m_focus_pulse_time += 0.032f;
    if (m_focus_pulse_time > 6.283f)
        m_focus_pulse_time -= 6.283f;

    layout();
    return true;
}

void pause_overlay::on_button_pressed(pad_button button_press, bool is_auto_repeat) {
    static_cast<void>(is_auto_repeat);

    if (m_buttons.empty())
        return;

    switch (button_press) {
    case pad_button::dpad_up:
    case pad_button::ls_up:
        m_selected_button = (pause_overlay_button_value)std::max(0, static_cast<int>(m_selected_button) - 1);
        break;
    case pad_button::dpad_down:
    case pad_button::ls_down:
        m_selected_button = (pause_overlay_button_value)std::min(static_cast<int>(m_buttons.size()) - 1, static_cast<int>(m_selected_button) + 1);
        break;
    case pad_button::circle:
    case pad_button::cross:
        [[fallthrough]]; // Its better to handle X and O below, since they can depend on settings
    default: {
        if (is_confirm_button(button_press)) {
            switch (m_selected_button) {
            case PAUSE_BUTTON_RESUME:
                m_session_controller.set_pause_reason(app::AppSessionPauseReason::All, false);
                break;
            case PAUSE_BUTTON_EXIT:
                m_session_controller.set_pause_reason(app::AppSessionPauseReason::All, false);
                m_session_controller.request_stop();
                break;
            default:
                break;
                return;
            }
        }
        if (is_cancel_button(button_press)) {
            // Handle cancel button here
        }
        break;
    }
    }
}

void pause_overlay::on_touch_pressed(float vx, float vy) {
    if (m_buttons.empty())
        return;

    const auto confirm_button = (m_sys_button == SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE)
        ? pad_button::circle
        : pad_button::cross;

    for (size_t i = 0; i < m_buttons.size(); i++) {
        const auto &btn = m_buttons[i];
        if (vx >= btn.bg.x && vx <= btn.bg.x + btn.bg.w
            && vy >= btn.bg.y && vy <= btn.bg.y + btn.bg.h) {
            m_selected_button = btn.value;
            on_button_pressed(confirm_button, false);
            return;
        }
    }
}

compiled_resource pause_overlay::get_compiled() {
    compiled_resource result;

    if (!visible)
        return result;

    result.add(m_bg_dimmer.get_compiled());
    result.add(m_card.get_compiled());
    result.add(m_title.get_compiled());

    for (auto &button : m_buttons) {
        button.bg.back_color = (button.value == m_selected_button)
            ? k_color_btn_selected
            : k_color_btn_normal;
        result.add(button.bg.get_compiled());
        result.add(button.text.get_compiled());
    }

    draw_focus_ring(result);

    return result;
}

bool pause_overlay::is_confirm_button(pad_button button) const {
    if (m_sys_button == SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE)
        return button == pad_button::circle;
    return button == pad_button::cross;
}

bool pause_overlay::is_cancel_button(pad_button button) const {
    if (m_sys_button == SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE)
        return button == pad_button::cross;
    return button == pad_button::circle;
}

void pause_overlay::draw_focus_ring(compiled_resource &res) const {
    if (m_buttons.empty() || m_selected_button < 0
        || m_selected_button >= static_cast<int>(m_buttons.size())) {
        return;
    }

    const auto &selected = m_buttons[m_selected_button];
    const float pulse = 0.5f + 0.5f * std::sin(m_focus_pulse_time * 3.0f);
    const float a = 0.85f + 0.15f * pulse;

    rounded_rect ring;
    ring.set_pos(selected.bg.x, selected.bg.y);
    ring.set_size(selected.bg.w, selected.bg.h);
    ring.back_color = { k_color_focus_ring.r, k_color_focus_ring.g, k_color_focus_ring.b, 0.15f * a };
    ring.border_size = k_focus_ring_thickness;
    ring.border_color = { k_color_focus_ring.r, k_color_focus_ring.g, k_color_focus_ring.b, a };
    ring.border_radius = k_button_radius;
    res.add(ring.get_compiled());
}

} // namespace overlay

#endif
