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

#include <ngs/rate_resampler.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <numbers>
#include <vector>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace ngs {
namespace {
constexpr uint32_t PHASES = 128;
constexpr uint32_t MIN_TAPS = 16;
// The lowest pass band is 1/8: sound played more than 8 times faster has some aliasing
constexpr uint32_t BANKS_PER_OCTAVE = 4;
constexpr uint32_t BANK_COUNT = 3 * BANKS_PER_OCTAVE + 1;
constexpr uint32_t MAX_HALF_TAPS = MIN_TAPS * 8 / 2;

constexpr double MIN_STEP = 1.0 / 256.0;
constexpr double MAX_STEP = 64.0;

// A windowed sinc for each phase, and the difference with the next phase
struct FilterBank {
    uint32_t taps = 0;
    std::vector<float> coefficients;
    std::vector<float> differences;
};

double bessel_i0(const double x) {
    double term = 1.0;
    double sum = 1.0;
    for (int k = 1; term > sum * 1e-12; k++) {
        term *= (x * 0.5 / k) * (x * 0.5 / k);
        sum += term;
    }
    return sum;
}

FilterBank design_bank(const uint32_t index) {
    constexpr double beta = 8.0;
    const double band = std::exp2(-static_cast<double>(index) / BANKS_PER_OCTAVE);
    FilterBank bank;
    bank.taps = std::min<uint32_t>((static_cast<uint32_t>(std::ceil(MIN_TAPS / band)) + 3) & ~3u, MAX_HALF_TAPS * 2);
    const double half = bank.taps / 2.0;
    const double cutoff = 0.95 * band;
    const double window_scale = 1.0 / bessel_i0(beta);

    std::vector<double> phases((PHASES + 1) * bank.taps);
    for (uint32_t phase = 0; phase <= PHASES; phase++) {
        double *const filter = phases.data() + static_cast<size_t>(phase) * bank.taps;
        double sum = 0.0;
        for (uint32_t tap = 0; tap < bank.taps; tap++) {
            const double x = tap - (half - 1.0) - static_cast<double>(phase) / PHASES;
            const double edge = x / half;
            const double window = std::abs(edge) < 1.0 ? bessel_i0(beta * std::sqrt(1.0 - edge * edge)) * window_scale : 0.0;
            const double angle = std::numbers::pi * cutoff * x;
            filter[tap] = (std::abs(angle) < 1e-9 ? 1.0 : std::sin(angle) / angle) * window;
            sum += filter[tap];
        }
        for (uint32_t tap = 0; tap < bank.taps; tap++)
            filter[tap] /= sum;
    }

    bank.coefficients.resize(PHASES * bank.taps);
    bank.differences.resize(PHASES * bank.taps);
    for (size_t i = 0; i < bank.coefficients.size(); i++) {
        bank.coefficients[i] = static_cast<float>(phases[i]);
        bank.differences[i] = static_cast<float>(phases[i + bank.taps] - phases[i]);
    }
    return bank;
}

const FilterBank &bank_for(const double step) {
    static std::array<FilterBank, BANK_COUNT> banks;
    static std::array<std::once_flag, BANK_COUNT> designed;
    const double octaves = step > 1.0 ? std::log2(step) : 0.0;
    const uint32_t index = std::min<uint32_t>(static_cast<uint32_t>(std::ceil(octaves * BANKS_PER_OCTAVE - 1e-6)), BANK_COUNT - 1);
    std::call_once(designed[index], [index]() { banks[index] = design_bank(index); });
    return banks[index];
}

void interpolate(const FilterBank &bank, const float *frames, const double fraction, float *output) {
    const double phase = fraction * PHASES;
    const uint32_t phase_index = std::min(static_cast<uint32_t>(phase), PHASES - 1);
    const float between = static_cast<float>(phase - phase_index);
    const float *const coefficients = bank.coefficients.data() + static_cast<size_t>(phase_index) * bank.taps;
    const float *const differences = bank.differences.data() + static_cast<size_t>(phase_index) * bank.taps;
#ifdef __ARM_NEON
    float32x4_t left = vdupq_n_f32(0.0f);
    float32x4_t right = vdupq_n_f32(0.0f);
    const float32x4_t weight = vdupq_n_f32(between);
    for (uint32_t tap = 0; tap < bank.taps; tap += 4) {
        const float32x4_t filter = vfmaq_f32(vld1q_f32(coefficients + tap), vld1q_f32(differences + tap), weight);
        const float32x4x2_t input = vld2q_f32(frames + tap * 2);
        left = vfmaq_f32(left, input.val[0], filter);
        right = vfmaq_f32(right, input.val[1], filter);
    }
    const float32x2_t left_sums = vadd_f32(vget_low_f32(left), vget_high_f32(left));
    const float32x2_t right_sums = vadd_f32(vget_low_f32(right), vget_high_f32(right));
    vst1_f32(output, vpadd_f32(left_sums, right_sums));
#else
    float left = 0.0f;
    float right = 0.0f;
    for (uint32_t tap = 0; tap < bank.taps; tap++) {
        const float filter = coefficients[tap] + differences[tap] * between;
        left += frames[tap * 2] * filter;
        right += frames[tap * 2 + 1] * filter;
    }
    output[0] = left;
    output[1] = right;
#endif
}
} // namespace

void StereoRateResampler::start() {
    // Silence comes before the sound
    if (history.empty()) {
        history.clear();
        history.ensure_available_frames(MAX_HALF_TAPS);
        position = MAX_HALF_TAPS;
    }
}

void StereoRateResampler::pass_through(const uint8_t *input, const uint32_t input_frames) {
    if (!input || input_frames == 0)
        return;

    start();
    const uint32_t kept = std::min(input_frames, MAX_HALF_TAPS);
    history.append_bytes(input + static_cast<size_t>(input_frames - kept) * sizeof(float) * 2, kept);
    history.consume_frames(kept);
    history.compact();
    position = MAX_HALF_TAPS;
}

uint32_t StereoRateResampler::process(const uint8_t *input, const uint32_t input_frames, const double source_rate, const double dest_rate, PCMFrameQueue &output) {
    if (!input || input_frames == 0 || !(dest_rate > 0.0) || !std::isfinite(source_rate))
        return 0;

    start();
    active = true;
    history.append_bytes(input, input_frames);

    const double step = std::clamp(source_rate / dest_rate, MIN_STEP, MAX_STEP);
    const FilterBank &bank = bank_for(step);
    const uint32_t half_taps = bank.taps / 2;
    const uint32_t available = history.available_frames();
    const float *const frames = reinterpret_cast<const float *>(history.read_bytes());

    // A frame is made from as many of those after it as before it
    uint32_t produced = 0;
    if (position + half_taps < available) {
        const uint32_t room = static_cast<uint32_t>((available - half_taps - position) / step) + 2;
        const size_t old_samples = output.samples.size();
        output.samples.resize(old_samples + static_cast<size_t>(room) * 2);
        float *destination = output.samples.data() + old_samples;
        while (produced < room) {
            const uint32_t frame = static_cast<uint32_t>(position);
            if (frame + half_taps >= available)
                break;
            interpolate(bank, frames + static_cast<size_t>(frame + 1 - half_taps) * 2, position - frame, destination);
            destination += 2;
            position += step;
            produced++;
        }
        output.samples.resize(old_samples + static_cast<size_t>(produced) * 2);
    }

    const uint32_t next_frame = static_cast<uint32_t>(position);
    const uint32_t unused = std::min(next_frame > MAX_HALF_TAPS ? next_frame - MAX_HALF_TAPS : 0, available);
    history.consume_frames(unused);
    history.compact();
    position -= unused;

    return produced;
}

} // namespace ngs
