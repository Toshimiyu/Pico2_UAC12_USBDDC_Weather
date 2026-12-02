/*
* Copyright (c) 2026 Toshimiyu 
*
* Released under the MIT license
* https://opensource.org/licenses/mit-license.php
*/

#include "spectrum.h"
#include "common.h"
#include "hardware/sync.h"
#include "arm_math.h"
#include <math.h>
#include <stdatomic.h>
#include <string.h>

#define FFT_BINS (FFT_LEN / 2 + 1)
#define LOW_FFT_LEN 8192
#define LOW_BAND_COUNT 3
#define CAPTURE_BUFFERS 2
#define DB_FLOOR (-80.0f)
#define DB_LUT_MIN_EXP (-27)
#define DB_LUT_EXP_COUNT (1 - DB_LUT_MIN_EXP)
#define DB_LUT_MANTISSA_COUNT 256

typedef enum { BUFFER_FREE, BUFFER_FILLING, BUFFER_READY, BUFFER_PROCESSING } buffer_state_t;
static float capture[CAPTURE_BUFFERS][2][FFT_LEN];
static volatile buffer_state_t state[CAPTURE_BUFFERS] = {BUFFER_FILLING, BUFFER_FREE};
static volatile int8_t ready_index = -1;
static uint8_t fill_index = 0;
static uint16_t capture_pos = 0;
static atomic_uint_least32_t capture_generation;
static uint32_t ready_generation;
static uint32_t processing_generation;
static float window[FFT_LEN];
static float fft_input[FFT_LEN];
static float fft_output[FFT_LEN];

#define SUPPORTED_RATE_COUNT 6
static const uint32_t supported_rates[SUPPORTED_RATE_COUNT] = {
44100u, 48000u, 88200u, 96000u, 176400u, 192000u
};

// Use a longer Goertzel window for the first three center frequencies at high sample rates.
static float low_goertzel_coeff[LOW_BAND_COUNT];
static float low_goertzel_gain[LOW_BAND_COUNT];
static float low_goertzel_q1[2][LOW_BAND_COUNT];
static float low_goertzel_q2[2][LOW_BAND_COUNT];
static volatile uint8_t low_goertzel_levels[2][LOW_BAND_COUNT];
static float low_goertzel_window[LOW_FFT_LEN];
static uint16_t low_goertzel_pos;
static uint16_t low_goertzel_window_len;
static uint8_t low_goertzel_window_stride;
static bool low_goertzel_enabled;

// Center-frequency FFT bins and their precomputed A-weighted power coefficients.
static uint16_t center_bin[SUPPORTED_RATE_COUNT][SPECTRUM_BAND_COUNT];
static float center_gain[SUPPORTED_RATE_COUNT][SPECTRUM_BAND_COUNT];

static uint8_t power_to_level_lut[DB_LUT_EXP_COUNT][DB_LUT_MANTISSA_COUNT];
static float hann_sum;
static arm_rfft_fast_instance_f32 fft;
static bool initialized;
static bool discard_next_frame;
static int8_t processing_index = -1;
static uint8_t processing_rate; // rate tables latched at the start of a frame (left and right use the same)
static uint8_t active_rate_index = 0;

// ISO 266:1997 nominal center frequencies selected for the 11 FFT display points.
static const float center_frequencies[SPECTRUM_BAND_COUNT] =
{
63.0f, 125.0f, 250.0f, 500.0f, 1000.0f, 2000.0f,
4000.0f, 8000.0f, 12500.0f, 16000.0f, 20000.0f
};

// IEC 61672 A-weighting amplitude gain (approximately 1.0 at 1 kHz).
static float a_weight_gain(float f)
{
const float f2 = f * f;
const float numerator = 12194.0f * 12194.0f * f2 * f2;
const float denominator = (f2 + 20.6f * 20.6f) *
sqrtf((f2 + 107.7f * 107.7f) * (f2 + 737.9f * 737.9f)) *
(f2 + 12194.0f * 12194.0f);
if (denominator <= 0.0f) return 0.0f;
return powf(10.0f, (2.0f + 20.0f * log10f(numerator / denominator)) / 20.0f);
}

static uint8_t power_to_level(float power)
{
if (!(power > 0.0f)) return 0;
union { float f; uint32_t u; } bits = { .f = power };
const int exponent = (int)((bits.u >> 23) & 0xffu) - 127;
if (exponent < DB_LUT_MIN_EXP) return 0;
if (exponent > 0) return 100;
const uint8_t mantissa = (uint8_t)((bits.u >> 15) & 0xffu);
return power_to_level_lut[exponent - DB_LUT_MIN_EXP][mantissa];
}

// Precompute the nearest FFT bin and nominal-center A-weighted coefficient per display point.
static void build_rate_tables(uint8_t rate, float normalization)
{
const float bin_hz = (float)supported_rates[rate] / (float)FFT_LEN;
for (uint8_t band = 0; band < SPECTRUM_BAND_COUNT; ++band) {
    uint16_t bin = (uint16_t)(center_frequencies[band] / bin_hz + 0.5f);
    if (bin < 1) bin = 1;
    if (bin >= FFT_BINS) bin = FFT_BINS - 1;
    const float a = a_weight_gain(center_frequencies[band]);
    center_bin[rate][band] = bin;
    center_gain[rate][band] = normalization * normalization * a * a;
}
}

void spectrum_init(void)
{
if (arm_rfft_fast_init_f32(&fft, FFT_LEN) != ARM_MATH_SUCCESS) return;

// Create the Hann window table in RAM (computed once at startup).
hann_sum = 0.0f;
for (uint32_t i = 0; i < FFT_LEN; ++i) {
    window[i] = 0.5f - 0.5f * cosf(6.28318530718f * (float)i / (float)(FFT_LEN - 1));
    hann_sum += window[i];
}
for (uint32_t i = 0; i < LOW_FFT_LEN; ++i)
    low_goertzel_window[i] = 0.5f - 0.5f * cosf(6.28318530718f * (float)i / (float)(LOW_FFT_LEN - 1));
const float normalization = 2.0f / hann_sum;
for (uint8_t rate = 0; rate < SUPPORTED_RATE_COUNT; ++rate)
    build_rate_tables(rate, normalization);

// Precompute the approximate power-to-dBFS display conversion at startup.
// Runtime FFT processing then uses a bit-field lookup instead of sqrt/log.
for (int exponent = DB_LUT_MIN_EXP; exponent <= 0; ++exponent) {
    float exponent_scale = 1.0f;
    for (int e = 0; e > exponent; --e) exponent_scale *= 0.5f;
    for (uint16_t mantissa = 0; mantissa < DB_LUT_MANTISSA_COUNT; ++mantissa) {
        const float significand = 1.0f + (float)mantissa / 256.0f;
        const float power = significand * exponent_scale;
        const float dbfs = 10.0f * log10f(power);
        float scaled = (dbfs - DB_FLOOR) * (100.0f / -DB_FLOOR);
        if (scaled < 0.0f) scaled = 0.0f;
        if (scaled > 100.0f) scaled = 100.0f;
        power_to_level_lut[exponent - DB_LUT_MIN_EXP][mantissa] = (uint8_t)(scaled + 0.5f);
    }
}
initialized = true;
}

void spectrum_set_sample_rate(uint32_t sample_rate)
{
for (uint8_t rate = 0; rate < SUPPORTED_RATE_COUNT; ++rate) {
if (sample_rate == supported_rates[rate]) {
spectrum_feed_restart();
active_rate_index = rate;
low_goertzel_enabled = rate >= 2;
low_goertzel_pos = 0;
memset(low_goertzel_q1, 0, sizeof(low_goertzel_q1));
memset(low_goertzel_q2, 0, sizeof(low_goertzel_q2));
memset((void *)low_goertzel_levels, 0, sizeof(low_goertzel_levels));
if (low_goertzel_enabled) {
    // Keep low-band resolution close to 22 Hz while avoiding an unnecessarily
    // long update window at 88.2/96 kHz.
    low_goertzel_window_len = rate < 4 ? LOW_FFT_LEN / 2 : LOW_FFT_LEN;
    low_goertzel_window_stride = LOW_FFT_LEN / low_goertzel_window_len;
    float low_window_sum = 0.0f;
    for (uint16_t i = 0; i < low_goertzel_window_len; ++i)
        low_window_sum += low_goertzel_window[i * low_goertzel_window_stride];
    const float normalization = 2.0f / low_window_sum;
    const float normalization_power = normalization * normalization;
    for (uint8_t band = 0; band < LOW_BAND_COUNT; ++band) {
        const float frequency = center_frequencies[band];
        const float omega = 6.28318530718f * frequency / (float)sample_rate;
        const float a = a_weight_gain(frequency);
        low_goertzel_coeff[band] = 2.0f * cosf(omega);
        low_goertzel_gain[band] = normalization_power * a * a;
    }
}
return;
}
}
}

void spectrum_feed_restart(void)
{
// A ready or processing frame remains owned by Core1; its generation makes
// it ineligible for display without changing its buffer state here.
atomic_fetch_add_explicit(&capture_generation, 1u, memory_order_release);
capture_pos = 0;
low_goertzel_pos = 0;
memset(low_goertzel_q1, 0, sizeof(low_goertzel_q1));
memset(low_goertzel_q2, 0, sizeof(low_goertzel_q2));
memset((void *)low_goertzel_levels, 0, sizeof(low_goertzel_levels));
}

uint32_t spectrum_generation(void)
{
return atomic_load_explicit(&capture_generation, memory_order_acquire);
}

uint32_t spectrum_processing_generation(void)
{
return processing_generation;
}

static inline void low_goertzel_feed(float left, float right)
{
if (!low_goertzel_enabled) return;
const float window = low_goertzel_window[low_goertzel_pos * low_goertzel_window_stride];
const float input[2] = {left * (1.0f / 2147483648.0f) * window, right * (1.0f / 2147483648.0f) * window};
for (uint8_t channel = 0; channel < 2; ++channel) {
    for (uint8_t band = 0; band < LOW_BAND_COUNT; ++band) {
        const float q0 = input[channel] + low_goertzel_coeff[band] * low_goertzel_q1[channel][band] - low_goertzel_q2[channel][band];
        low_goertzel_q2[channel][band] = low_goertzel_q1[channel][band];
        low_goertzel_q1[channel][band] = q0;
    }
}
if (++low_goertzel_pos < low_goertzel_window_len) return;

for (uint8_t channel = 0; channel < 2; ++channel) {
    float band_power[LOW_BAND_COUNT] = {0.0f};
    for (uint8_t band = 0; band < LOW_BAND_COUNT; ++band) {
        const float q1 = low_goertzel_q1[channel][band];
        const float q2 = low_goertzel_q2[channel][band];
        const float magnitude_sq = q1 * q1 + q2 * q2 - low_goertzel_coeff[band] * q1 * q2;
        band_power[band] = magnitude_sq * low_goertzel_gain[band];
        low_goertzel_q1[channel][band] = 0.0f;
        low_goertzel_q2[channel][band] = 0.0f;
    }
    for (uint8_t band = 0; band < LOW_BAND_COUNT; ++band) {
        low_goertzel_levels[channel][band] = power_to_level(band_power[band]);
    }
}
low_goertzel_pos = 0;
}

void spectrum_feed(float left_q31, float right_q31)
{
if (!initialized) return;
low_goertzel_feed(left_q31, right_q31);
if (state[fill_index] != BUFFER_FILLING) {
const uint8_t other = fill_index ^ 1u;
if (state[other] != BUFFER_FREE) return;
__dmb();
fill_index = other;
state[fill_index] = BUFFER_FILLING;
capture_pos = 0;
}
capture[fill_index][0][capture_pos] = left_q31 * (1.0f / 2147483648.0f);
capture[fill_index][1][capture_pos] = right_q31 * (1.0f / 2147483648.0f);
if (++capture_pos < FFT_LEN) return;

if (ready_index < 0) {
    state[fill_index] = BUFFER_READY;
    ready_generation = spectrum_generation();
    __dmb();
    ready_index = (int8_t)fill_index;
    const uint8_t other = fill_index ^ 1u;
    if (state[other] == BUFFER_FREE) {
        fill_index = other;
        state[fill_index] = BUFFER_FILLING;
    }
} else {
    // Discard this analysis frame when the previous one has not been consumed.
}
capture_pos = 0;
}

void spectrum_feed_block(const float *left_q31, const float *right_q31, uint32_t length)
{
if (!initialized) return;
for (uint32_t i = 0; i < length; ++i)
spectrum_feed(left_q31[i], right_q31[i]);
}

// Compute |X|^2 for the specified bin (before applying coefficients).
static inline float bin_magnitude_sq(uint16_t bin)
{
float real, imag;
if (bin == FFT_LEN / 2) { real = fft_output[1]; imag = 0.0f; }
else { real = fft_output[2 * bin]; imag = fft_output[2 * bin + 1]; }
return real * real + imag * imag;
}

static void calculate_channel(const float *samples, uint8_t rate, uint8_t bands[SPECTRUM_BAND_COUNT])
{
// Use the Hann window table in RAM for preprocessing with multiplication only.
for (uint32_t i = 0; i < FFT_LEN; ++i) fft_input[i] = samples[i] * window[i];
arm_rfft_fast_f32(&fft, fft_input, fft_output, 0);

float power[SPECTRUM_BAND_COUNT] = {0};

// Measure one nearest FFT bin per nominal center frequency using its precomputed A-weighting.
for (uint8_t band = 0; band < SPECTRUM_BAND_COUNT; ++band) {
    power[band] = bin_magnitude_sq(center_bin[rate][band]) * center_gain[rate][band];
    bands[band] = power_to_level(power[band]);
}
}

bool spectrum_process_left(uint8_t left[SPECTRUM_BAND_COUNT])
{
if (processing_index >= 0) return false;
if (!initialized || ready_index < 0) return false;
const uint8_t index = (uint8_t)ready_index;
__dmb();
const uint32_t generation = ready_generation;
ready_index = -1;
if (generation != spectrum_generation()) {
__dmb();
state[index] = BUFFER_FREE;
return false;
}
if (discard_next_frame) {
discard_next_frame = false;
__dmb();
state[index] = BUFFER_FREE;
return false;
}
discard_next_frame = true;
state[index] = BUFFER_PROCESSING;
processing_index = (int8_t)index;
processing_generation = generation;
processing_rate = active_rate_index;
calculate_channel(capture[index][0], processing_rate, left);
if (low_goertzel_enabled) {
    for (uint8_t band = 0; band < LOW_BAND_COUNT; ++band) {
        left[band] = low_goertzel_levels[0][band];
    }
}
return true;
}

bool spectrum_process_right(uint8_t right[SPECTRUM_BAND_COUNT])
{
if (processing_index < 0) return false;
const uint8_t index = (uint8_t)processing_index;
calculate_channel(capture[index][1], processing_rate, right);
if (low_goertzel_enabled) {
    for (uint8_t band = 0; band < LOW_BAND_COUNT; ++band) {
        right[band] = low_goertzel_levels[1][band];
    }
}
__dmb();
state[index] = BUFFER_FREE;
processing_index = -1;
return processing_generation == spectrum_generation();
}
