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

#pragma once

// The in-game menus' words in the console's language. The host (the Switch's
// home screen, whose translations these are) sets a lookup that takes the
// English text as its key, with {} (or {0}..{9}) for parts; without one, or for
// text it has no entry for, the English is shown.

#include <string>
#include <string_view>
#include <vector>

namespace overlay {

using words_lookup = std::string (*)(std::string_view english, const std::vector<std::string> &parts);

void set_words(words_lookup lookup);

std::string words(std::string_view english, const std::vector<std::string> &parts = {});

template <typename... Parts>
std::string words_of(std::string_view english, const Parts &...parts) {
    return words(english, { std::string(parts)... });
}

} // namespace overlay
