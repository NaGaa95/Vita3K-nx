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

#include <ngs/system.h>

namespace ngs {

// Plays stereo sound at any rate. The rate can change at any time without a click: the place
// between two frames where the next one is read from is kept.
struct StereoRateResampler {
    // The frames before the next one to produce, then those it can be made from
    PCMFrameQueue history;
    double position = 0.0;
    // Left the rate of the system since the voice started
    bool active = false;

    void reset() {
        history.clear();
        position = 0.0;
        active = false;
    }

    // Sound that is played as it is, which what is resampled next follows
    void pass_through(const uint8_t *input, uint32_t input_frames);
    // Returns how many frames were added to output
    uint32_t process(const uint8_t *input, uint32_t input_frames, double source_rate, double dest_rate, PCMFrameQueue &output);

private:
    void start();
};

} // namespace ngs
