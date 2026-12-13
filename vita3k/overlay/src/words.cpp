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

#include <overlay/words.h>

#include <atomic>

namespace overlay {

static std::atomic<words_lookup> s_lookup{ nullptr };

void set_words(words_lookup lookup) {
    s_lookup.store(lookup, std::memory_order_release);
}

// English: the parts in order ({} or {N}).
static std::string english_with(std::string_view text, const std::vector<std::string> &parts) {
    std::string out;
    size_t next = 0;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '{' && i + 1 < text.size()) {
            size_t index = next;
            size_t close = i + 1;
            if (text[close] >= '0' && text[close] <= '9')
                index = static_cast<size_t>(text[close++] - '0');
            if (close < text.size() && text[close] == '}') {
                if (index < parts.size())
                    out += parts[index];
                if (index == next)
                    next++;
                i = close;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

std::string words(std::string_view english, const std::vector<std::string> &parts) {
    if (const words_lookup lookup = s_lookup.load(std::memory_order_acquire))
        return lookup(english, parts);
    return parts.empty() ? std::string(english) : english_with(english, parts);
}

} // namespace overlay
