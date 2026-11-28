#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <getopt.h>
#include <langinfo.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <pipewire/filter.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/raw.h>
#include <spa/param/latency-utils.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>

enum { LEFT, RIGHT, CHANNELS };
enum { LIMITER_BUFFER_SIZE = 2048 };
enum { MIC_HIGH_PASS_HZ = 200, MIC_HIGH_PASS_SECTIONS = 8 };
enum { SPECTRUM_FFT_SIZE = 4096, SPECTRUM_BUFFER_SIZE = 32768, SPECTRUM_MAX_WIDTH = 120 };
enum {
    METER_SCALE = 65536,
    METER_REFRESH_MS = 125,
    PEAK_HISTORY_SLOTS = 3000 / METER_REFRESH_MS,
};
enum {
    INPUT_SHORTCUTS = 9,
    DUCKING_DISABLED = 1U << INPUT_SHORTCUTS,
    FADE_BITS_SHIFT = INPUT_SHORTCUTS + 1,
    MIC_HIGH_PASS_ENABLED = 1U << (FADE_BITS_SHIFT + INPUT_SHORTCUTS),
    LEVEL_STEP_DB = 3,
    INPUT_FADE_SECONDS = 6,
    DEFAULT_DUCK_THRESHOLD_DBFS = -33,
};
enum key_state { KEY_PLAIN, KEY_ESCAPE, KEY_SEQUENCE, KEY_FRENCH };
static const float limiter_ceiling = 0.8912509f; /* -1 dBFS */
static const float monitor_limiter_ceiling = 0.15848932f; /* -16 dBFS */
static const double monitor_limiter_hold_seconds = 0.500;
static const double monitor_limiter_release_seconds = 0.200;
static const int64_t limiter_lookahead_ns = 2000000;
static const double limiter_release_seconds = 0.075;
static const double ducked_gain = 0.15848931924611134; /* -16 dB */
static const double gain_smoothing_seconds = 0.002;
static const double high_pass_toggle_seconds = 0.020;
static const char *const channel_names[] = { "FL", "FR" };
static const char *const output_names[] = { "output_FL", "output_FR" };
static const char *const music_port_names[] = { "music_FL", "music_FR" };
static const char music_input_prefix[] = "music:";
static const char monitor_suffix[] = ".monitor";
static const char mixer_node_name[] = "livemix-mixer";
static const char *const meter_channels[] = { "L", "R" };
static const char fade_shortcuts[] = "azertyuio";
static const char gain_shortcuts[] = "qwsxdcfvgbhnj,k;l:";

struct mixer;

struct peak_meter {
    float block_peak[CHANNELS];
    atomic_uint peak[CHANNELS];
    unsigned latest[CHANNELS];
};

struct spectrum_frame {
    float samples[CHANNELS];
    unsigned rate;
};

struct spectrum {
    struct spectrum_frame audio[SPECTRUM_BUFFER_SIZE];
    atomic_uint written, released;
    unsigned displayed;
    double window[SPECTRUM_FFT_SIZE];
    double real[SPECTRUM_FFT_SIZE], imag[SPECTRUM_FFT_SIZE];
    double power[SPECTRUM_FFT_SIZE / 2 + 1];
    unsigned rate;
};

struct meter_display {
    struct peak_meter output;
    struct spectrum *spectrum;
    atomic_uint duck_gain;
    atomic_uint monitor_gain_bits;
    atomic_uint limiter_reduction;
    atomic_uint controls;
    size_t peak_history_slot;
    struct spa_source *keyboard;
    struct termios saved_terminal;
    enum key_state key_state;
    bool enabled;
    bool open;
    bool utf8;
    char notice[256];
};

struct route {
    void *dsp_port;
    char port_name[32];
    uint32_t from;
    uint32_t to;
    struct pw_proxy *link;
    struct spa_hook listener, info_listener;
    const char *source_name;
    struct mixer *mixer;
    bool retry_pending;
    bool reported_error;
};

struct high_pass_section {
    double b0, a1, a2;
};

struct high_pass_state {
    double z1, z2;
};

struct input {
    char *name;
    size_t sink_name_length;
    bool is_music;
    struct high_pass_state high_pass_state[CHANNELS][MIC_HIGH_PASS_SECTIONS];
    float gain;
    int gain_offset_db;
    atomic_uint target_gain_bits;
    double current_gain;
    double target_gain;
    double volume;
    double fade_step;
    uint64_t fade_remaining;
    bool mute_target;
    atomic_uint displayed_volume;
    const float *samples[CHANNELS];
    struct peak_meter meter;
    unsigned peak_history[PEAK_HISTORY_SLOTS];
    struct route routes[CHANNELS];
    bool reported;
    bool found;
};

struct graph_object {
    struct spa_list entry;
    uint32_t id;
    struct pw_properties *props;
    bool removing;
    bool settling;
};

struct playback_connection {
    struct spa_list entry;
    uint32_t source, destination;
    size_t channel;
    bool passive;
    struct route processed;
};

struct gain_limit {
    uint64_t frame;
    float gain;
};

struct limiter {
    uint64_t frame;
    uint32_t lookahead;
    double release_step;
    double gain;
    double gain_sum;
    float gain_history[LIMITER_BUFFER_SIZE];
    float audio[LIMITER_BUFFER_SIZE][CHANNELS];
    struct gain_limit limits[LIMITER_BUFFER_SIZE];
    size_t head, count;
};

struct monitor_limiter {
    double gain;
    double release_step;
    uint32_t hold_frames;
    uint32_t hold_remaining;
};

struct ducking {
    double speech_power;
    double gain;
    double detector_step;
    double attack_step;
    double release_step;
    uint32_t hold_frames;
    uint32_t hold_remaining;
};

struct mixer {
    const char *name;
    struct input *inputs;
    size_t n_inputs;
    bool has_monitors;
    bool mic_high_pass;
    struct high_pass_section high_pass_sections[MIC_HIGH_PASS_SECTIONS];
    double high_pass_mix, high_pass_step;
    void *outputs[CHANNELS];
    void *music_outputs[CHANNELS];
    struct route output_routes[CHANNELS];
    struct spa_fraction rate;
    uint64_t fade_frames;
    double gain_smoothing;
    struct limiter limiter;
    struct monitor_limiter monitor_limiter;
    struct ducking ducking;
    int duck_threshold_dbfs;
    atomic_uint duck_threshold_power_bits;
    struct meter_display meters;

    struct pw_main_loop *main_loop;
    struct pw_loop *loop;
    struct spa_source *graph_changed;
    struct spa_source *link_retry;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct pw_filter *filter;
    struct pw_proxy *virtual_mic;
    struct spa_hook virtual_mic_listener;
    uint32_t output_node;
    struct spa_hook core_listener, registry_listener, filter_listener;
    struct spa_list nodes, ports, links, playback;
    bool want_processed, processed, exiting;
    int restore_seq;
    int startup_seq;
    bool published;
    bool retry_scheduled;
    int status;
};

static void finish_mixer(struct mixer *mixer);

static void close_keyboard(struct mixer *mixer)
{
    struct meter_display *display = &mixer->meters;
    if (!display->keyboard)
        return;
    pw_loop_destroy_source(mixer->loop, display->keyboard);
    display->keyboard = NULL;
    while (tcsetattr(STDIN_FILENO, TCSANOW, &display->saved_terminal) < 0 && errno == EINTR)
        continue;
}

static void close_meter_screen(struct mixer *mixer)
{
    struct meter_display *display = &mixer->meters;
    close_keyboard(mixer);
    if (!display->open)
        return;
    fputs("\033[?1049l", stderr);
    fflush(stderr);
    display->open = false;
}

static void mixer_notice(struct mixer *mixer, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    if (mixer->meters.open)
        vsnprintf(mixer->meters.notice, sizeof(mixer->meters.notice), format, args);
    else {
        fputs("livemix: ", stderr);
        vfprintf(stderr, format, args);
        fputc('\n', stderr);
    }
    va_end(args);
}

static void stop(struct mixer *mixer, const char *message)
{
    close_meter_screen(mixer);
    fprintf(stderr, "livemix: %s\n", message);
    mixer->status = EXIT_FAILURE;
    finish_mixer(mixer);
}

static void publish_max(atomic_uint *peak, unsigned value)
{
    unsigned previous = atomic_load_explicit(peak, memory_order_relaxed);
    /* Accumulate between screen refreshes without waiting on the main loop. */
    while (value > previous && !atomic_compare_exchange_weak_explicit(
        peak, &previous, value, memory_order_relaxed, memory_order_relaxed))
        continue;
}

static void publish_peaks(struct peak_meter *meter)
{
    for (size_t ch = 0; ch < CHANNELS; ch++) {
        unsigned value = (unsigned)(SPA_MIN(meter->block_peak[ch], 16.0f) * METER_SCALE);
        publish_max(&meter->peak[ch], value);
    }
}

static void reset_block_peaks(struct peak_meter *meter)
{
    meter->block_peak[LEFT] = meter->block_peak[RIGHT] = 0.0f;
}

static void reset_limiter(struct limiter *limiter, double hz)
{
    double delay = hz * limiter_lookahead_ns / SPA_NSEC_PER_SEC;

    limiter->lookahead = (uint32_t)SPA_CLAMP(delay + 0.5, 1.0, LIMITER_BUFFER_SIZE - 1);
    limiter->release_step = SPA_MIN(1.0, 1.0 / (hz * limiter_release_seconds));
    limiter->frame = 0;
    limiter->head = limiter->count = 0;
    limiter->gain = 1.0f;
    limiter->gain_sum = limiter->lookahead + 1;
}

static void reset_ducking(struct ducking *ducking, double hz)
{
    const double detector_seconds = 0.005;
    const double attack_seconds = 0.010;
    const double hold_seconds = 0.500;
    const double release_seconds = 0.450;

    *ducking = (struct ducking){
        .gain = 1.0,
        .detector_step = SPA_MIN(1.0, 1.0 / (hz * detector_seconds)),
        .attack_step = SPA_MIN(1.0, 1.0 / (hz * attack_seconds)),
        .release_step = SPA_MIN(1.0, 1.0 / (hz * release_seconds)),
        .hold_frames = (uint32_t)(hz * hold_seconds + 0.5),
    };
}

static float background_gain(struct ducking *ducking, double mic_peak, double threshold_power,
                             bool enabled)
{
    if (enabled) {
        double power = mic_peak * mic_peak;
        ducking->speech_power += (power - ducking->speech_power) * ducking->detector_step;
        if (ducking->speech_power >= threshold_power)
            ducking->hold_remaining = ducking->hold_frames;
        else if (ducking->hold_remaining)
            ducking->hold_remaining--;
    } else {
        ducking->speech_power = 0.0;
        ducking->hold_remaining = 0;
    }

    bool speaking = ducking->speech_power >= threshold_power || ducking->hold_remaining;
    double target = speaking ? ducked_gain : 1.0;
    double step = speaking ? ducking->attack_step : ducking->release_step;
    ducking->gain += (target - ducking->gain) * step;
    if (fabs(target - ducking->gain) < 0.000001)
        ducking->gain = target;
    return (float)ducking->gain;
}

static bool input_muted(unsigned controls, size_t input)
{
    return input < INPUT_SHORTCUTS && (controls & (1U << input));
}

static bool input_fades(unsigned controls, size_t input)
{
    return input < INPUT_SHORTCUTS && (controls & (1U << (FADE_BITS_SHIFT + input)));
}

static unsigned float_to_bits(float value)
{
    unsigned bits;
    _Static_assert(sizeof(bits) == sizeof(value), "float must fit in an unsigned value");
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static float read_atomic_float(const atomic_uint *source)
{
    unsigned bits = atomic_load_explicit(source, memory_order_relaxed);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static void set_duck_threshold(struct mixer *mixer, int dbfs)
{
    double power = pow(10.0, dbfs / 10.0);
    if (power < FLT_TRUE_MIN || power > FLT_MAX)
        return;
    mixer->duck_threshold_dbfs = dbfs;
    atomic_store_explicit(&mixer->duck_threshold_power_bits, float_to_bits((float)power),
                          memory_order_relaxed);
}

static void prepare_input_volume(struct input *input, bool muted, bool fade,
                                 uint64_t fade_frames, uint64_t previous_fade_frames)
{
    double target = muted ? 0.0 : 1.0;
    if (!fade) {
        input->volume = target;
        input->fade_remaining = 0;
    } else if (muted != input->mute_target) {
        input->fade_remaining = input->volume == target ? 0 : fade_frames;
        if (input->fade_remaining)
            input->fade_step = (target - input->volume) / fade_frames;
    } else if (input->fade_remaining && fade_frames != previous_fade_frames) {
        /* Preserve the remaining fade time if PipeWire changes sample rates. */
        double remaining = (double)input->fade_remaining * fade_frames / previous_fade_frames;
        input->fade_remaining = (uint64_t)SPA_MAX(1.0, remaining + 0.5);
        input->fade_step = (target - input->volume) / input->fade_remaining;
    }
    input->mute_target = muted;
}

static float window_gain(struct limiter *limiter, uint64_t frame, float gain)
{
    /* Keep the most restrictive gain at the head of the lookahead window. */
    if (limiter->count && frame - limiter->limits[limiter->head].frame > limiter->lookahead) {
        limiter->head = (limiter->head + 1) % LIMITER_BUFFER_SIZE;
        limiter->count--;
    }
    while (limiter->count) {
        size_t tail = (limiter->head + limiter->count - 1) % LIMITER_BUFFER_SIZE;
        if (limiter->limits[tail].gain < gain)
            break;
        limiter->count--;
    }
    size_t tail = (limiter->head + limiter->count) % LIMITER_BUFFER_SIZE;
    limiter->limits[tail] = (struct gain_limit){ .frame = frame, .gain = gain };
    limiter->count++;
    return limiter->limits[limiter->head].gain;
}

static double advance_limiter_gain(double gain, double target, double release_step)
{
    if (target - gain > 0.000001)
        return gain + (target - gain) * release_step;
    return target;
}

static void reset_monitor_limiter(struct monitor_limiter *limiter, double hz)
{
    *limiter = (struct monitor_limiter){
        .gain = 1.0,
        .release_step = SPA_MIN(1.0, 1.0 / (hz * monitor_limiter_release_seconds)),
        .hold_frames = (uint32_t)(hz * monitor_limiter_hold_seconds + 0.5),
    };
}

static void limit_monitor_frame(struct monitor_limiter *limiter, float samples[CHANNELS])
{
    for (size_t ch = 0; ch < CHANNELS; ch++) {
        if (!isfinite(samples[ch]))
            samples[ch] = 0.0f;
    }
    float peak = SPA_MAX(fabsf(samples[LEFT]), fabsf(samples[RIGHT]));
    /* Each peak that needs the current cut or more starts a new hold. */
    double target = peak > monitor_limiter_ceiling ? (double)monitor_limiter_ceiling / peak : 1.0;
    if (target < 1.0 && target <= limiter->gain) {
        limiter->gain = target;
        limiter->hold_remaining = limiter->hold_frames;
    } else if (limiter->hold_remaining) {
        limiter->hold_remaining--;
    } else {
        limiter->gain = advance_limiter_gain(limiter->gain, target, limiter->release_step);
    }
    if (limiter->gain != 1.0) {
        for (size_t ch = 0; ch < CHANNELS; ch++)
            samples[ch] *= limiter->gain;
    }
}

static double limit_frame(struct limiter *limiter, float samples[CHANNELS])
{
    uint64_t frame = limiter->frame++;
    size_t slot = frame % LIMITER_BUFFER_SIZE;
    uint32_t window = limiter->lookahead + 1;

    for (size_t ch = 0; ch < CHANNELS; ch++)
        limiter->audio[slot][ch] = isfinite(samples[ch]) ? samples[ch] : 0.0f;

    float peak = SPA_MAX(fabsf(limiter->audio[slot][LEFT]), fabsf(limiter->audio[slot][RIGHT]));
    float allowed = peak > limiter_ceiling ? limiter_ceiling / peak : 1.0f;
    float minimum = window_gain(limiter, frame, allowed);
    float oldest = frame < window ? 1.0f :
                   limiter->gain_history[(frame - window) % LIMITER_BUFFER_SIZE];

    /* The delayed peak is inside every window in this average, so the attack
     * ramps down in time for it to reach the output. */
    limiter->gain_sum += (double)minimum - oldest;
    limiter->gain_history[slot] = minimum;
    double target = SPA_CLAMP(limiter->gain_sum / window, 0.0, 1.0);
    limiter->gain = advance_limiter_gain(limiter->gain, target, limiter->release_step);

    if (frame < limiter->lookahead) {
        samples[LEFT] = samples[RIGHT] = 0.0f;
        return 1.0;
    }
    const float *delayed = limiter->audio[(frame - limiter->lookahead) % LIMITER_BUFFER_SIZE];
    peak = SPA_MAX(fabsf(delayed[LEFT]), fabsf(delayed[RIGHT]));
    double gain = limiter->gain;
    /* Bound rounding error with the same gain on both channels. */
    if (peak > limiter_ceiling)
        gain = SPA_MIN(gain, (double)limiter_ceiling / peak);
    for (size_t ch = 0; ch < CHANNELS; ch++)
        samples[ch] = delayed[ch] * gain;
    return gain;
}

static void reset_mic_high_pass(struct mixer *mixer, double rate)
{
    double omega = 2.0 * M_PI * MIC_HIGH_PASS_HZ / rate;
    double sine = sin(omega), cosine = cos(omega);
    /* Butterworth pole pairs, from lowest to highest Q. */
    for (size_t i = 0; i < MIC_HIGH_PASS_SECTIONS; i++) {
        double alpha = sine * cos(M_PI * (2 * i + 1) / (4 * MIC_HIGH_PASS_SECTIONS));
        double a0 = 1.0 + alpha;
        mixer->high_pass_sections[i] = (struct high_pass_section){
            .b0 = (1.0 + cosine) / (2.0 * a0),
            .a1 = -2.0 * cosine / a0,
            .a2 = (1.0 - alpha) / a0,
        };
    }
}

static double filter_mic_sample(const struct high_pass_section sections[MIC_HIGH_PASS_SECTIONS],
                                struct high_pass_state state[MIC_HIGH_PASS_SECTIONS],
                                double sample)
{
    for (size_t i = 0; i < MIC_HIGH_PASS_SECTIONS; i++) {
        const struct high_pass_section *section = &sections[i];
        double scaled = section->b0 * sample;
        double output = scaled + state[i].z1;
        state[i].z1 = -2.0 * scaled - section->a1 * output + state[i].z2;
        state[i].z2 = scaled - section->a2 * output;
        sample = output;
    }
    return sample;
}

static void process(void *data, struct spa_io_position *position)
{
    struct mixer *mixer = data;
    struct limiter *limiter = &mixer->limiter;
    bool metering = mixer->meters.enabled;
    unsigned controls = metering ?
        atomic_load_explicit(&mixer->meters.controls, memory_order_relaxed) :
        (mixer->mic_high_pass ? MIC_HIGH_PASS_ENABLED : 0);
    bool ducking_enabled = !(controls & DUCKING_DISABLED);
    double high_pass_target = (controls & MIC_HIGH_PASS_ENABLED) ? 1.0 : 0.0;
    double threshold_power = read_atomic_float(&mixer->duck_threshold_power_bits);
    struct spa_fraction rate = position->clock.rate;
    uint32_t frames = position->clock.duration;
    uint64_t previous_fade_frames = mixer->fade_frames;
    float *outputs[CHANNELS], *music_outputs[CHANNELS];
    double minimum_limiter_gain = 1.0;
    struct spectrum *spectrum = mixer->meters.spectrum;
    unsigned spectrum_begin = 0, spectrum_frames = 0;
    unsigned sample_rate = rate.num && rate.denom ? rate.denom / rate.num : 48000;
    if (spectrum) {
        spectrum_begin = atomic_load_explicit(&spectrum->written, memory_order_relaxed);
        unsigned released = atomic_load_explicit(&spectrum->released, memory_order_acquire);
        spectrum_frames = SPA_MIN(frames, SPECTRUM_BUFFER_SIZE - (spectrum_begin - released));
    }

    bool rate_changed = !limiter->lookahead || rate.num != mixer->rate.num ||
                        rate.denom != mixer->rate.denom;
    if (rate_changed) {
        double hz = rate.num && rate.denom ? (double)rate.denom / rate.num : 48000.0;
        if (!limiter->lookahead)
            mixer->high_pass_mix = high_pass_target;
        reset_limiter(limiter, hz);
        reset_monitor_limiter(&mixer->monitor_limiter, hz);
        reset_ducking(&mixer->ducking, hz);
        reset_mic_high_pass(mixer, hz);
        mixer->high_pass_step = SPA_MIN(1.0, 1.0 / (hz * high_pass_toggle_seconds));
        mixer->fade_frames = (uint64_t)SPA_MAX(1.0, hz * INPUT_FADE_SECONDS + 0.5);
        mixer->gain_smoothing = SPA_MIN(1.0, 1.0 / (hz * gain_smoothing_seconds));
        mixer->rate = rate;
    }
    bool filter_mics = high_pass_target > 0.0 || mixer->high_pass_mix > 0.0;
    bool reset_high_pass = rate_changed || (filter_mics && mixer->high_pass_mix == 0.0);

    for (size_t ch = 0; ch < CHANNELS; ch++) {
        outputs[ch] = pw_filter_get_dsp_buffer(mixer->outputs[ch], frames);
        music_outputs[ch] = pw_filter_get_dsp_buffer(mixer->music_outputs[ch], frames);
    }
    if (metering)
        reset_block_peaks(&mixer->meters.output);
    for (size_t i = 0; i < mixer->n_inputs; i++) {
        struct input *input = &mixer->inputs[i];
        bool high_pass = filter_mics && !input->is_music;
        if (metering)
            reset_block_peaks(&input->meter);
        prepare_input_volume(input, input_muted(controls, i), input_fades(controls, i),
                             mixer->fade_frames, previous_fade_frames);
        input->target_gain = metering ? read_atomic_float(&input->target_gain_bits) : input->gain;
        bool silent = input->volume == 0.0 && input->fade_remaining == 0;
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            const float *samples = pw_filter_get_dsp_buffer(input->routes[ch].dsp_port, frames);
            input->samples[ch] = silent && !high_pass ? NULL : samples;
            if (high_pass) {
                struct high_pass_state *state = input->high_pass_state[ch];
                for (size_t section = 0; section < MIC_HIGH_PASS_SECTIONS; section++) {
                    /* Discard disconnected state and keep silent tails out of denormal range. */
                    if (reset_high_pass || !samples ||
                        (fabs(state[section].z1) < 1e-24 && fabs(state[section].z2) < 1e-24))
                        state[section] = (struct high_pass_state){0};
                }
            }
        }
    }

    for (uint32_t frame = 0; frame < frames; frame++) {
        double high_pass_mix = mixer->high_pass_mix;
        if (high_pass_mix != high_pass_target) {
            double step = mixer->high_pass_step;
            high_pass_mix += SPA_CLAMP(high_pass_target - high_pass_mix, -step, step);
            mixer->high_pass_mix = high_pass_mix;
        }
        float voice[CHANNELS] = {0};
        float background[CHANNELS] = {0};
        float mic_peak = 0.0f;
        for (size_t i = 0; i < mixer->n_inputs; i++) {
            struct input *input = &mixer->inputs[i];
            if (input->fade_remaining) {
                input->volume += input->fade_step;
                if (--input->fade_remaining == 0)
                    input->volume = input->mute_target ? 0.0 : 1.0;
            }
            if (input->current_gain != input->target_gain) {
                double difference = input->target_gain - input->current_gain;
                if (fabs(difference) <= input->target_gain * 0.0001)
                    input->current_gain = input->target_gain;
                else
                    input->current_gain += difference * mixer->gain_smoothing;
            }
            double input_gain = input->current_gain * input->volume;
            float *bus = input->is_music ? background : voice;
            for (size_t ch = 0; ch < CHANNELS; ch++) {
                if (!input->samples[ch])
                    continue;
                double dry = input->samples[ch][frame];
                if (high_pass_mix > 0.0 && !input->is_music) {
                    if (!isfinite(dry))
                        dry = 0.0;
                    double wet = filter_mic_sample(mixer->high_pass_sections,
                                                   input->high_pass_state[ch], dry);
                    dry = high_pass_mix == 1.0 ? wet : dry + (wet - dry) * high_pass_mix;
                }
                float sample = dry * input_gain;
                if (!isfinite(sample))
                    continue;
                bus[ch] += sample;
                float amplitude = fabsf(sample);
                if (metering)
                    input->meter.block_peak[ch] = SPA_MAX(input->meter.block_peak[ch], amplitude);
                /* Measure individual mics so phase cancellation cannot hide speech. */
                if (!input->is_music && ducking_enabled)
                    mic_peak = SPA_MAX(mic_peak, amplitude);
            }
        }
        if (mixer->has_monitors)
            limit_monitor_frame(&mixer->monitor_limiter, background);
        float gain = background_gain(&mixer->ducking, mic_peak, threshold_power, ducking_enabled);
        float samples[CHANNELS];
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            float music = background[ch] * gain;
            if (music_outputs[ch])
                music_outputs[ch][frame] = music;
            samples[ch] = voice[ch] + music;
        }
        double limiter_gain = limit_frame(limiter, samples);
        if (frame < spectrum_frames) {
            unsigned slot = (spectrum_begin + frame) % SPECTRUM_BUFFER_SIZE;
            spectrum->audio[slot] = (struct spectrum_frame){
                .samples = { samples[LEFT], samples[RIGHT] }, .rate = sample_rate,
            };
        }
        if (metering)
            minimum_limiter_gain = SPA_MIN(minimum_limiter_gain, limiter_gain);
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            if (metering)
                mixer->meters.output.block_peak[ch] =
                    SPA_MAX(mixer->meters.output.block_peak[ch], fabsf(samples[ch]));
            if (outputs[ch])
                outputs[ch][frame] = samples[ch];
        }
    }
    if (spectrum_frames)
        atomic_store_explicit(&spectrum->written, spectrum_begin + spectrum_frames,
                              memory_order_release);
    if (metering) {
        for (size_t i = 0; i < mixer->n_inputs; i++) {
            struct input *input = &mixer->inputs[i];
            publish_peaks(&input->meter);
            unsigned volume = (unsigned)(SPA_CLAMP(input->volume, 0.0, 1.0) * METER_SCALE);
            atomic_store_explicit(&input->displayed_volume, volume, memory_order_relaxed);
        }
        publish_peaks(&mixer->meters.output);
        publish_max(&mixer->meters.limiter_reduction,
                    (unsigned)((1.0 - minimum_limiter_gain) * METER_SCALE));
        if (mixer->has_monitors)
            atomic_store_explicit(&mixer->meters.monitor_gain_bits,
                                  float_to_bits((float)mixer->monitor_limiter.gain),
                                  memory_order_relaxed);
        atomic_store_explicit(&mixer->meters.duck_gain, (unsigned)(mixer->ducking.gain * METER_SCALE),
                              memory_order_relaxed);
    }
}

static void destroy_link(struct route *route)
{
    if (route->link) {
        spa_hook_remove(&route->listener);
        spa_hook_remove(&route->info_listener);
        pw_proxy_destroy(route->link);
        route->link = NULL;
    }
}

static bool schedule_graph_retry(struct mixer *mixer)
{
    if (mixer->retry_scheduled)
        return true;

    /* Give device-switching scripts time to settle and avoid a tight retry loop. */
    struct timespec delay = { .tv_nsec = 250000000 };
    int result = pw_loop_update_timer(mixer->loop, mixer->link_retry, &delay, NULL, false);
    if (result < 0) {
        mixer_notice(mixer, "cannot schedule a link retry: %s", spa_strerror(result));
        return false;
    }
    mixer->retry_scheduled = true;
    return true;
}

static void schedule_link_retry(struct route *route)
{
    route->retry_pending = schedule_graph_retry(route->mixer);
}

static void link_removed(void *data)
{
    struct route *route = data;
    destroy_link(route);
    schedule_link_retry(route);
}

static void link_error(void *data, int seq, int error, const char *message)
{
    struct route *route = data;
    (void)seq;
    if (!route->reported_error) {
        mixer_notice(route->mixer, "%s to %s: %s (%s)", route->source_name, route->port_name,
                     message, spa_strerror(error));
        route->reported_error = true;
    }
    schedule_link_retry(route);
}

static const struct pw_proxy_events link_events = {
    PW_VERSION_PROXY_EVENTS,
    .removed = link_removed,
    .error = link_error,
};

static void link_info(void *data, const struct pw_link_info *info)
{
    struct route *route = data;
    if (!(info->change_mask & PW_LINK_CHANGE_MASK_STATE))
        return;
    if (info->state == PW_LINK_STATE_ERROR || info->state == PW_LINK_STATE_UNLINKED) {
        if (info->state == PW_LINK_STATE_ERROR && !route->reported_error) {
            mixer_notice(route->mixer, "%s to %s: %s", route->source_name, route->port_name,
                         info->error ? info->error : "link negotiation failed");
            route->reported_error = true;
        }
        schedule_link_retry(route);
    } else if (info->state == PW_LINK_STATE_PAUSED || info->state == PW_LINK_STATE_ACTIVE) {
        route->reported_error = false;
        route->retry_pending = false;
    }
}

static const struct pw_link_events link_info_events = {
    PW_VERSION_LINK_EVENTS,
    .info = link_info,
};

static struct pw_proxy *create_link(struct mixer *mixer, uint32_t from, uint32_t to,
                                    bool linger, bool passive)
{
    char out_id[16], in_id[16];
    snprintf(out_id, sizeof(out_id), "%u", from);
    snprintf(in_id, sizeof(in_id), "%u", to);
    const struct spa_dict_item items[] = {
        { PW_KEY_LINK_OUTPUT_PORT, out_id },
        { PW_KEY_LINK_INPUT_PORT, in_id },
        { PW_KEY_OBJECT_LINGER, linger ? "true" : "false" },
        { PW_KEY_LINK_PASSIVE, passive ? "true" : "false" },
    };
    const struct spa_dict props = SPA_DICT_INIT_ARRAY(items);

    return pw_core_create_object(mixer->core, "link-factory",
                    PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &props, 0);
}

static void set_route(struct mixer *mixer, struct route *route, uint32_t from, uint32_t to)
{
    if (route->from != from || route->to != to) {
        destroy_link(route);
        route->from = from;
        route->to = to;
        route->retry_pending = false;
        route->reported_error = false;
    }
    if (route->link || route->retry_pending || from == SPA_ID_INVALID || to == SPA_ID_INVALID)
        return;

    route->link = create_link(mixer, from, to, false, false);
    if (route->link) {
        pw_proxy_add_listener(route->link, &route->listener, &link_events, route);
        pw_proxy_add_object_listener(route->link, &route->info_listener, &link_info_events, route);
    } else {
        if (!route->reported_error) {
            mixer_notice(mixer, "cannot link %s to %s: %s",
                         route->source_name, route->port_name, strerror(errno));
            route->reported_error = true;
        }
        schedule_link_retry(route);
    }
}

static const char *property(const struct graph_object *object, const char *key)
{
    return pw_properties_get(object->props, key);
}

static uint32_t port_node(const struct graph_object *port)
{
    uint32_t id;
    return pw_properties_fetch_uint32(port->props, PW_KEY_NODE_ID, &id) == 0
        ? id : SPA_ID_INVALID;
}

static void source_ports(const struct mixer *mixer, uint32_t node, bool monitor,
                         uint32_t ids[CHANNELS])
{
    uint32_t first = SPA_ID_INVALID, second = SPA_ID_INVALID, mono = SPA_ID_INVALID;
    struct graph_object *port;
    spa_list_for_each(port, &mixer->ports, entry) {
        const char *channel = property(port, PW_KEY_AUDIO_CHANNEL);
        const char *format = property(port, PW_KEY_FORMAT_DSP);
        if (port_node(port) != node || !spa_streq(property(port, PW_KEY_PORT_DIRECTION), "out") ||
            spa_atob(property(port, PW_KEY_PORT_MONITOR)) != monitor ||
            (!channel && !spa_streq(format, "32 bit float mono audio")))
            continue;

        if (port->id < first) {
            second = first;
            first = port->id;
        } else if (port->id < second) {
            second = port->id;
        }
        if (spa_streq(channel, "MONO"))
            mono = SPA_MIN(mono, port->id);
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            if (spa_streq(channel, channel_names[ch]))
                ids[ch] = SPA_MIN(ids[ch], port->id);
        }
    }

    if (mono != SPA_ID_INVALID && ids[LEFT] == SPA_ID_INVALID && ids[RIGHT] == SPA_ID_INVALID)
        first = second = mono;
    for (size_t ch = 0; ch < CHANNELS; ch++) {
        if (ids[ch] == SPA_ID_INVALID) {
            uint32_t other = ids[1 - ch];
            ids[ch] = first == other && second != SPA_ID_INVALID ? second : first;
        }
    }
}

static void find_source(const struct mixer *mixer, const struct input *input,
                        uint32_t own_node, uint32_t ids[CHANNELS])
{
    uint32_t best_node = SPA_ID_INVALID;
    bool best_is_monitor = true;
    struct graph_object *node;
    spa_list_for_each(node, &mixer->nodes, entry) {
        const char *name = property(node, PW_KEY_NODE_NAME);
        if (!name || node->id == own_node)
            continue;

        bool exact = strcmp(name, input->name) == 0;
        bool monitor = input->sink_name_length > 0 &&
                       strlen(name) == input->sink_name_length &&
                       strncmp(name, input->name, input->sink_name_length) == 0;
        if (!exact && !monitor)
            continue;
        if ((!best_is_monitor && monitor) ||
            (best_is_monitor == monitor && node->id >= best_node))
            continue;

        uint32_t ports[] = { SPA_ID_INVALID, SPA_ID_INVALID };
        source_ports(mixer, node->id, monitor, ports);
        if (exact && ports[LEFT] == SPA_ID_INVALID) {
            const char *media_class = property(node, PW_KEY_MEDIA_CLASS);

            /* Some virtual sources expose their capture channels as monitor ports. */
            if (spa_streq(media_class, "Audio/Source") ||
                (media_class && spa_strstartswith(media_class, "Audio/Source/")))
                source_ports(mixer, node->id, true, ports);
        }
        if (ports[LEFT] != SPA_ID_INVALID) {
            memcpy(ids, ports, sizeof(ports));
            best_node = node->id;
            best_is_monitor = monitor;
        }
    }
}

static uint32_t find_port(const struct mixer *mixer, uint32_t node, const char *direction,
                          const char *key, const char *value)
{
    struct graph_object *port;
    spa_list_for_each(port, &mixer->ports, entry) {
        if (port_node(port) == node && spa_streq(property(port, PW_KEY_PORT_DIRECTION), direction) &&
            spa_streq(property(port, key), value))
            return port->id;
    }
    return SPA_ID_INVALID;
}

static struct graph_object *find_object(const struct spa_list *list, uint32_t id)
{
    struct graph_object *object;
    spa_list_for_each(object, list, entry) {
        if (object->id == id)
            return object;
    }
    return NULL;
}

static int music_channel(const struct mixer *mixer, uint32_t source, uint32_t destination)
{
    int channel = -1;
    for (size_t i = 0; i < mixer->n_inputs; i++) {
        const struct input *input = &mixer->inputs[i];
        const struct graph_object *port = find_object(&mixer->ports, input->routes[LEFT].from);
        if (port && port_node(port) == destination)
            return -1;  /* Feeding a monitored sink would feed back into LiveMix. */
        if (!input->is_music)
            continue;
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            if (input->routes[ch].from == source && channel < 0)
                channel = (int)ch;
        }
    }
    return channel;
}

static bool link_ports(const struct graph_object *link, uint32_t *from, uint32_t *to)
{
    return !link->removing &&
           pw_properties_fetch_uint32(link->props, PW_KEY_LINK_OUTPUT_PORT, from) == 0 &&
           pw_properties_fetch_uint32(link->props, PW_KEY_LINK_INPUT_PORT, to) == 0;
}

static void take_over_playback(struct mixer *mixer)
{
    struct graph_object *link;
    spa_list_for_each(link, &mixer->links, entry) {
        uint32_t from, to;
        if (link->settling || !link_ports(link, &from, &to))
            continue;
        const struct graph_object *port = find_object(&mixer->ports, to);
        if (!port)
            continue;
        uint32_t destination = port_node(port);
        const struct graph_object *node = find_object(&mixer->nodes, destination);
        if (!node || !spa_streq(property(node, PW_KEY_MEDIA_CLASS), "Audio/Sink"))
            continue;
        int channel = music_channel(mixer, from, destination);
        if (channel < 0)
            continue;
        const char *position = property(port, PW_KEY_AUDIO_CHANNEL);
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            if (spa_streq(position, channel_names[ch]))
                channel = (int)ch;
        }

        struct playback_connection *connection;
        bool saved = false;
        spa_list_for_each(connection, &mixer->playback, entry) {
            if (connection->source == from && connection->destination == to) {
                saved = true;
                break;
            }
        }
        if (!saved) {
            connection = calloc(1, sizeof(*connection));
            if (!connection) {
                mixer_notice(mixer, "cannot save desktop playback link: out of memory");
                return;
            }
            connection->source = from;
            connection->destination = to;
            connection->channel = (size_t)channel;
            connection->passive = spa_atob(property(link, PW_KEY_LINK_PASSIVE));
            connection->processed = (struct route){
                .from = SPA_ID_INVALID, .to = SPA_ID_INVALID,
                .mixer = mixer, .source_name = music_port_names[channel],
            };
            snprintf(connection->processed.port_name, sizeof(connection->processed.port_name),
                     "playback port %u", to);
        }
        if (pw_registry_destroy(mixer->registry, link->id) < 0) {
            if (!saved)
                free(connection);
            continue;
        }
        link->removing = true;
        if (!saved)
            spa_list_append(&mixer->playback, &connection->entry);
    }
}

static void remove_playback(struct playback_connection *connection)
{
    destroy_link(&connection->processed);
    spa_list_remove(&connection->entry);
    free(connection);
}

static void restore_playback(struct mixer *mixer)
{
    mixer->processed = false;
    struct playback_connection *connection, *next;
    spa_list_for_each(connection, &mixer->playback, entry)
        destroy_link(&connection->processed);
    spa_list_for_each_safe(connection, next, &mixer->playback, entry) {
        bool restored = false;
        struct graph_object *link;
        spa_list_for_each(link, &mixer->links, entry) {
            uint32_t from, to;
            if (link_ports(link, &from, &to) &&
                from == connection->source && to == connection->destination) {
                restored = true;
                break;
            }
        }
        if (!restored && find_object(&mixer->ports, connection->source) &&
            find_object(&mixer->ports, connection->destination)) {
            struct pw_proxy *link = create_link(mixer, connection->source,
                                                connection->destination, true, connection->passive);
            if (link)
                pw_proxy_destroy(link);
            else
                mixer_notice(mixer, "cannot restore playback port %u: %s",
                             connection->destination, strerror(errno));
        }
        remove_playback(connection);
    }
    /* Wait for the restored raw links to appear before taking them over again. */
    mixer->restore_seq = pw_core_sync(mixer->core, PW_ID_CORE, 0);
}

static void reconcile_playback(struct mixer *mixer, const uint32_t music_ports[CHANNELS])
{
    if (mixer->restore_seq > 0 || mixer->exiting)
        return;
    if (!mixer->want_processed) {
        if (mixer->processed)
            restore_playback(mixer);
        return;
    }
    if (music_ports[LEFT] == SPA_ID_INVALID || music_ports[RIGHT] == SPA_ID_INVALID)
        return;

    mixer->processed = true;
    take_over_playback(mixer);
    struct playback_connection *connection;
    spa_list_for_each(connection, &mixer->playback, entry) {
        /* Several inputs can share one playback port. Send the combined bus once. */
        bool duplicate = false;
        struct playback_connection *previous;
        spa_list_for_each(previous, &mixer->playback, entry) {
            if (previous == connection)
                break;
            if (previous->destination == connection->destination &&
                previous->channel == connection->channel) {
                duplicate = true;
                break;
            }
        }
        uint32_t from = duplicate ? SPA_ID_INVALID : music_ports[connection->channel];
        set_route(mixer, &connection->processed, from, connection->destination);
    }
}

static void reconcile(void *data, uint64_t count)
{
    struct mixer *mixer = data;
    (void)count;
    if (!mixer->filter)
        return;
    uint32_t own_node = pw_filter_get_node_id(mixer->filter);
    if (own_node == SPA_ID_INVALID)
        return;

    bool output_ready = true;
    for (size_t ch = 0; ch < CHANNELS; ch++) {
        uint32_t from = find_port(mixer, own_node, "out", PW_KEY_PORT_NAME, output_names[ch]);
        uint32_t to = find_port(mixer, mixer->output_node, "in", PW_KEY_AUDIO_CHANNEL,
                                channel_names[ch]);
        set_route(mixer, &mixer->output_routes[ch], from, to);
        output_ready &= from != SPA_ID_INVALID && to != SPA_ID_INVALID;
    }
    uint32_t music_ports[CHANNELS];
    for (size_t ch = 0; ch < CHANNELS; ch++)
        music_ports[ch] = find_port(mixer, own_node, "out", PW_KEY_PORT_NAME, music_port_names[ch]);
    if (output_ready && !mixer->published) {
        fprintf(stderr, "livemix: virtual microphone %s\n", mixer->name);
        mixer->published = true;
    }
    for (size_t i = 0; i < mixer->n_inputs; i++) {
        struct input *input = &mixer->inputs[i];
        uint32_t from[] = { SPA_ID_INVALID, SPA_ID_INVALID };
        find_source(mixer, input, own_node, from);
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            struct route *route = &input->routes[ch];
            uint32_t to = find_port(mixer, own_node, "in", PW_KEY_PORT_NAME, route->port_name);
            set_route(mixer, route, from[ch], to);
        }
        bool found = from[LEFT] != SPA_ID_INVALID;
        if (!input->reported || input->found != found) {
            if (!mixer->meters.open)
                fprintf(stderr, "livemix: %s %s\n", found ? "found" : "waiting for",
                        input->name);
            input->reported = true;
            input->found = found;
        }
    }
    reconcile_playback(mixer, music_ports);
}

static void prepare_link_retry(struct route *route)
{
    if (!route->retry_pending)
        return;
    destroy_link(route);
    route->retry_pending = false;
}

static void retry_links(void *data, uint64_t expirations)
{
    struct mixer *mixer = data;
    mixer->retry_scheduled = false;
    struct graph_object *link;
    spa_list_for_each(link, &mixer->links, entry)
        link->settling = false;
    for (size_t ch = 0; ch < CHANNELS; ch++) {
        prepare_link_retry(&mixer->output_routes[ch]);
        for (size_t i = 0; i < mixer->n_inputs; i++)
            prepare_link_retry(&mixer->inputs[i].routes[ch]);
    }
    struct playback_connection *connection;
    spa_list_for_each(connection, &mixer->playback, entry)
        prepare_link_retry(&connection->processed);
    reconcile(mixer, expirations);
}

static void remove_object(struct graph_object *object)
{
    spa_list_remove(&object->entry);
    pw_properties_free(object->props);
    free(object);
}

static void global_added(void *data, uint32_t id, uint32_t permissions, const char *type,
                         uint32_t version, const struct spa_dict *props)
{
    struct mixer *mixer = data;
    struct spa_list *list;

    (void)permissions;
    (void)version;
    if (!props)
        return;
    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0)
        list = &mixer->nodes;
    else if (strcmp(type, PW_TYPE_INTERFACE_Port) == 0)
        list = &mixer->ports;
    else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0)
        list = &mixer->links;
    else
        return;

    struct graph_object *object = calloc(1, sizeof(*object));
    if (!object || !(object->props = pw_properties_new_dict(props))) {
        free(object);
        stop(mixer, "cannot store PipeWire graph objects: out of memory");
        return;
    }
    object->id = id;
    spa_list_append(list, &object->entry);
    uint32_t from, to;
    if (list == &mixer->links && mixer->processed && link_ports(object, &from, &to) &&
        music_channel(mixer, from, SPA_ID_INVALID) >= 0) {
        /* Let pw-link and device-switching scripts finish creating the raw links. */
        object->settling = schedule_graph_retry(mixer);
    }
    pw_loop_signal_event(mixer->loop, mixer->graph_changed);
}

static void global_removed(void *data, uint32_t id)
{
    struct mixer *mixer = data;
    if (id == mixer->output_node)
        stop(mixer, "virtual microphone was removed");
    struct playback_connection *connection, *next;
    spa_list_for_each_safe(connection, next, &mixer->playback, entry) {
        if (connection->source == id || connection->destination == id)
            remove_playback(connection);
    }
    struct spa_list *lists[] = { &mixer->nodes, &mixer->ports, &mixer->links };
    for (size_t i = 0; i < SPA_N_ELEMENTS(lists); i++) {
        struct graph_object *object;
        spa_list_for_each(object, lists[i], entry) {
            if (object->id == id) {
                remove_object(object);
                pw_loop_signal_event(mixer->loop, mixer->graph_changed);
                return;
            }
        }
    }
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = global_added,
    .global_remove = global_removed,
};

static void filter_state(void *data, enum pw_filter_state old, enum pw_filter_state state,
                         const char *error)
{
    struct mixer *mixer = data;
    if (state == PW_FILTER_STATE_ERROR)
        stop(mixer, error ? error : "PipeWire filter failed");
    else if (state == PW_FILTER_STATE_UNCONNECTED && old != PW_FILTER_STATE_UNCONNECTED)
        stop(mixer, "PipeWire filter disconnected");
    else if (state == PW_FILTER_STATE_PAUSED)
        pw_loop_signal_event(mixer->loop, mixer->graph_changed);
}

static const struct pw_filter_events filter_events = {
    PW_VERSION_FILTER_EVENTS,
    .state_changed = filter_state,
    .process = process,
};

static void core_error(void *data, uint32_t id, int seq, int error, const char *message)
{
    struct mixer *mixer = data;
    (void)seq;
    if (id == PW_ID_CORE) {
        stop(mixer, message);
        pw_main_loop_quit(mixer->main_loop);
    } else {
        mixer_notice(mixer, "PipeWire: %s (%s)", message, spa_strerror(error));
    }
}

static void finish_mixer(struct mixer *mixer)
{
    mixer->exiting = true;
    if (mixer->processed)
        restore_playback(mixer);
    if (mixer->restore_seq <= 0)
        pw_main_loop_quit(mixer->main_loop);
}

static void on_signal(void *data, int signal_number)
{
    (void)signal_number;
    finish_mixer(data);
}

static void *add_port(struct mixer *mixer, enum pw_direction direction,
                      const char *name, size_t channel)
{
    struct pw_properties *props = pw_properties_new(
        PW_KEY_PORT_NAME, name,
        PW_KEY_AUDIO_CHANNEL, channel_names[channel],
        PW_KEY_FORMAT_DSP, "32 bit float mono audio",
        NULL);
    if (!props)
        return NULL;

    return pw_filter_add_port(mixer->filter, direction,
                              PW_FILTER_PORT_FLAG_MAP_BUFFERS, 0, props, NULL, 0);
}

static int setup_filter(struct mixer *mixer)
{
    struct pw_properties *props = pw_properties_new(
        PW_KEY_NODE_NAME, mixer_node_name,
        PW_KEY_NODE_VIRTUAL, "true",
        PW_KEY_NODE_WANT_DRIVER, "true",
        PW_KEY_MEDIA_CLASS, "Filter/Audio",
        PW_KEY_MEDIA_TYPE, "Audio",
        NULL);
    if (!props)
        return -ENOMEM;

    mixer->filter = pw_filter_new(mixer->core, "livemix", props);
    if (!mixer->filter)
        return -errno;
    pw_filter_add_listener(mixer->filter, &mixer->filter_listener, &filter_events, mixer);

    for (size_t ch = 0; ch < CHANNELS; ch++) {
        struct route *route = &mixer->output_routes[ch];
        route->mixer = mixer;
        route->from = route->to = SPA_ID_INVALID;
        route->source_name = mixer_node_name;
        snprintf(route->port_name, sizeof(route->port_name), "%s", output_names[ch]);
        mixer->outputs[ch] = add_port(mixer, PW_DIRECTION_OUTPUT, output_names[ch], ch);
        if (!mixer->outputs[ch])
            return -errno;

        mixer->music_outputs[ch] = add_port(mixer, PW_DIRECTION_OUTPUT, music_port_names[ch], ch);
        if (!mixer->music_outputs[ch])
            return -errno;
    }
    for (size_t i = 0; i < mixer->n_inputs; i++) {
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            struct route *route = &mixer->inputs[i].routes[ch];
            route->mixer = mixer;
            snprintf(route->port_name, sizeof(route->port_name), "input_%zu_%s",
                     i + 1, channel_names[ch]);
            route->from = route->to = SPA_ID_INVALID;
            route->source_name = mixer->inputs[i].name;
            route->dsp_port = add_port(mixer, PW_DIRECTION_INPUT, route->port_name, ch);
            if (!route->dsp_port)
                return -errno;
        }
    }

    uint8_t buffer[128];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_process_latency_info latency = { .ns = limiter_lookahead_ns };
    const struct spa_pod *param = spa_process_latency_build(&builder, SPA_PARAM_ProcessLatency,
                                                            &latency);
    return pw_filter_connect(mixer->filter, PW_FILTER_FLAG_RT_PROCESS, &param, 1);
}

static void virtual_mic_bound(void *data, uint32_t id)
{
    struct mixer *mixer = data;
    mixer->output_node = id;
    pw_loop_signal_event(mixer->loop, mixer->graph_changed);
}

static void virtual_mic_error(void *data, int seq, int error, const char *message)
{
    (void)seq;
    (void)error;
    stop(data, message);
}

static const struct pw_proxy_events virtual_mic_events = {
    PW_VERSION_PROXY_EVENTS,
    .bound = virtual_mic_bound,
    .error = virtual_mic_error,
};

static int setup_output(struct mixer *mixer)
{
    const char *name = mixer->name;
    struct graph_object *existing = NULL;
    struct graph_object *node;
    spa_list_for_each(node, &mixer->nodes, entry) {
        if (!spa_streq(property(node, PW_KEY_NODE_NAME), name))
            continue;

        if (existing) {
            fprintf(stderr, "livemix: multiple PipeWire nodes are named '%s'\n", name);
            return -EEXIST;
        }
        existing = node;
    }
    if (existing) {
        if (!spa_streq(property(existing, PW_KEY_MEDIA_CLASS), "Audio/Source/Virtual") ||
            find_port(mixer, existing->id, "in", PW_KEY_AUDIO_CHANNEL, "FL") == SPA_ID_INVALID ||
            find_port(mixer, existing->id, "in", PW_KEY_AUDIO_CHANNEL, "FR") == SPA_ID_INVALID) {
            fprintf(stderr, "livemix: '%s' already exists and has no compatible stereo input\n",
                    name);
            return -EEXIST;
        }
        mixer->output_node = existing->id;
        fprintf(stderr, "livemix: using existing virtual microphone %s\n", name);
        return 0;
    }

    const struct spa_dict_item items[] = {
        { PW_KEY_FACTORY_NAME, "support.null-audio-sink" },
        { PW_KEY_NODE_NAME, name },
        { PW_KEY_NODE_DESCRIPTION, name },
        { PW_KEY_NODE_VIRTUAL, "true" },
        { PW_KEY_PRIORITY_SESSION, "1" },
        { PW_KEY_MEDIA_CLASS, "Audio/Source/Virtual" },
        { SPA_KEY_AUDIO_POSITION, "[ FL FR ]" },
        { "monitor.passthrough", "true" },
        { "adapter.auto-port-config", "{ mode = dsp monitor = true position = preserve }" },
    };
    const struct spa_dict props = SPA_DICT_INIT_ARRAY(items);
    mixer->virtual_mic = pw_core_create_object(mixer->core, "adapter", PW_TYPE_INTERFACE_Node,
                                               PW_VERSION_NODE, &props, 0);
    if (!mixer->virtual_mic)
        return -errno;
    pw_proxy_add_listener(mixer->virtual_mic, &mixer->virtual_mic_listener, &virtual_mic_events,
                         mixer);
    return 0;
}

static void core_done(void *data, uint32_t id, int seq)
{
    struct mixer *mixer = data;
    if (id != PW_ID_CORE)
        return;
    if (mixer->restore_seq > 0 && seq == mixer->restore_seq) {
        mixer->restore_seq = 0;
        if (mixer->exiting)
            pw_main_loop_quit(mixer->main_loop);
        else
            pw_loop_signal_event(mixer->loop, mixer->graph_changed);
        return;
    }
    if (seq != mixer->startup_seq || mixer->exiting)
        return;

    /* Also detect an instance started by a version that predates the lock. */
    struct graph_object *node;
    spa_list_for_each(node, &mixer->nodes, entry) {
        if (spa_streq(property(node, PW_KEY_NODE_NAME), mixer_node_name) &&
            spa_streq(property(node, PW_KEY_MEDIA_CLASS), "Filter/Audio")) {
            stop(mixer, "another LiveMix instance is already running");
            return;
        }
    }

    int result = setup_output(mixer);
    if (result >= 0)
        result = setup_filter(mixer);
    if (result < 0)
        stop(mixer, spa_strerror(result));
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = core_done,
    .error = core_error,
};

static unsigned shortcut_number(unsigned char key, bool accented)
{
    if (accented) {
        switch (key) {
        case 0xa9: return 2; /* é */
        case 0xa8: return 7; /* è */
        case 0xa7: return 9; /* ç */
        default: return 0;
        }
    }
    if (key >= '1' && key <= '9')
        return key - '0';

    switch (key) {
    case '&':  return 1;
    case '"':  return 3;
    case '\'': return 4;
    case '(':  return 5;
    case '-':  return 6;
    case '_':  return 8;
    default:   return 0;
    }
}

static void adjust_input_gain(struct input *input, int delta_db)
{
    int offset_db = input->gain_offset_db + delta_db;
    double gain = input->gain * pow(10.0, offset_db / 20.0);
    if (!isfinite(gain) || gain < FLT_TRUE_MIN || gain > FLT_MAX)
        return;
    input->gain_offset_db = offset_db;
    atomic_store_explicit(&input->target_gain_bits, float_to_bits((float)gain),
                          memory_order_relaxed);
}

static void handle_key(struct mixer *mixer, unsigned char key)
{
    struct meter_display *display = &mixer->meters;
    enum key_state state = display->key_state;
    if (key == 0x1b) {
        display->key_state = KEY_ESCAPE;
        return;
    }
    display->key_state = KEY_PLAIN;
    if (state == KEY_ESCAPE) {
        if (key == '[' || key == 'O')
            display->key_state = KEY_SEQUENCE;
        return;
    }
    if (state == KEY_SEQUENCE) {
        /* Ignore digits embedded in terminal escape sequences such as Page Up. */
        if (key >= 0x20 && key <= 0x3f)
            display->key_state = KEY_SEQUENCE;
        return;
    }

    bool accented = state == KEY_FRENCH && (key & 0xc0) == 0x80;
    if (!accented && key == 0xc3) {
        display->key_state = KEY_FRENCH;
        return;
    }
    if (!accented && key == '!') {
        atomic_fetch_xor_explicit(&display->controls, DUCKING_DISABLED, memory_order_relaxed);
        return;
    }
    if (!accented && key == '*') {
        atomic_fetch_xor_explicit(&display->controls, MIC_HIGH_PASS_ENABLED, memory_order_relaxed);
        return;
    }
    if (!accented && key == ' ') {
        mixer->want_processed = !mixer->want_processed;
        pw_loop_signal_event(mixer->loop, mixer->graph_changed);
        return;
    }
    if (!accented && (key == 'p' || key == 'm')) {
        int delta_db = key == 'p' ? LEVEL_STEP_DB : -LEVEL_STEP_DB;
        set_duck_threshold(mixer, mixer->duck_threshold_dbfs + delta_db);
        return;
    }

    const char *gain_key = !accented && key ? strchr(gain_shortcuts, key) : NULL;
    if (gain_key) {
        size_t key_index = (size_t)(gain_key - gain_shortcuts);
        size_t index = key_index / 2;
        if (index < mixer->n_inputs)
            adjust_input_gain(&mixer->inputs[index], key_index % 2 ? -LEVEL_STEP_DB : LEVEL_STEP_DB);
        return;
    }

    const char *fade_key = !accented && key ? strchr(fade_shortcuts, key) : NULL;
    unsigned number = fade_key ? (unsigned)(fade_key - fade_shortcuts) + 1 :
                                 shortcut_number(key, accented);
    if (number && number <= mixer->n_inputs) {
        unsigned mute_bit = 1U << (number - 1);
        unsigned fade_bit = mute_bit << FADE_BITS_SHIFT;
        unsigned controls = atomic_load_explicit(&display->controls, memory_order_relaxed);
        controls ^= mute_bit;
        controls = fade_key ? controls | fade_bit : controls & ~fade_bit;
        atomic_store_explicit(&display->controls, controls, memory_order_relaxed);
    }
}

static void read_keyboard(void *data, int fd, uint32_t mask)
{
    struct mixer *mixer = data;
    if (!(mask & SPA_IO_IN) || tcgetpgrp(fd) != getpgrp()) {
        close_keyboard(mixer);
        return;
    }

    unsigned char keys[64];
    ssize_t count = read(fd, keys, sizeof(keys));
    if (count <= 0) {
        if (count == 0 || (errno != EINTR && errno != EAGAIN))
            close_keyboard(mixer);
        return;
    }
    for (ssize_t i = 0; i < count; i++)
        handle_key(mixer, keys[i]);
}

static void open_keyboard(struct mixer *mixer)
{
    struct meter_display *display = &mixer->meters;
    if (tcgetpgrp(STDIN_FILENO) != getpgrp() ||
        tcgetattr(STDIN_FILENO, &display->saved_terminal) < 0)
        return;

    struct termios terminal = display->saved_terminal;
    terminal.c_lflag &= ~(ICANON | ECHO | ECHONL);
    terminal.c_iflag &= ~ISTRIP;
    terminal.c_cc[VMIN] = 1;
    terminal.c_cc[VTIME] = 0;
    struct spa_source *source = pw_loop_add_io(mixer->loop, STDIN_FILENO, SPA_IO_IN, false,
                                               read_keyboard, mixer);
    if (!source)
        return;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &terminal) < 0) {
        pw_loop_destroy_source(mixer->loop, source);
        return;
    }
    display->keyboard = source;
    display->key_state = KEY_PLAIN;
}

static void meter_text(FILE *out, const char *text, size_t width, bool pad)
{
    size_t length = strlen(text);
    for (size_t i = 0; i < SPA_MIN(length, width); i++) {
        unsigned char c = text[i];
        if (i + 1 == width && length > width)
            c = '~';
        fputc(c >= ' ' && c <= '~' ? c : '?', out);
    }
    if (pad && length < width)
        fprintf(out, "%*s", (int)(width - length), "");
}

static double meter_dbfs(unsigned peak)
{
    return peak ? 20.0 * log10((double)peak / METER_SCALE) : -INFINITY;
}

static void meter_channel(FILE *out, size_t ch, unsigned peak, unsigned width)
{
    double db = meter_dbfs(peak);
    fprintf(out, "  %s %+5.1f ", meter_channels[ch], db);

    unsigned fill = (unsigned)(SPA_CLAMP((db + 60.0) / 60.0, 0.0, 1.0) * width + 0.5);
    if (fill)
        fputs(db >= -3.0 ? "\033[31m" : db >= -12.0 ? "\033[33m" : "\033[32m", out);
    for (unsigned i = 0; i < fill; i++)
        fputc('#', out);
    if (fill)
        fputs("\033[0m", out);
    for (unsigned i = fill; i < width; i++)
        fputc('-', out);
}

enum { METER_LEVEL_WIDTH = 20, METER_SETTINGS_WIDTH = 16, METER_HISTORY_WIDTH = 10 };

struct meter_layout {
    unsigned name_width;
    unsigned bar_width;
    bool compact;
};

static void meter_row(FILE *out, const char *name, struct peak_meter *meter, unsigned shortcut,
                      const char *status, const char *marker, int percentage, double gain,
                      const unsigned *history, const struct meter_layout *layout)
{
    unsigned name_width = layout->name_width;
    if (shortcut) {
        fprintf(out, "%u ", shortcut);
        name_width -= 2;
    }
    unsigned marker_width = marker ? (unsigned)strlen(marker) : 0;
    if (percentage >= 0 && marker && name_width > marker_width + 3) {
        meter_text(out, name, name_width - marker_width - 1, true);
        fprintf(out, " %s", marker);
    } else {
        meter_text(out, name, name_width, true);
    }
    if (percentage >= 0) {
        fprintf(out, "  %3d%%", percentage);
        if (gain > 0.0) {
            double db = 20.0 * log10(gain);
            fprintf(out, " %+6.1f dB", fabs(db) < 0.05 ? 0.0 : db);
        } else {
            fprintf(out, " %6s dB", "-inf");
        }
    } else if (marker) {
        int width = layout->compact ? (int)marker_width : METER_SETTINGS_WIDTH - 2;
        fprintf(out, "  \033[1;31m%-*s\033[0m", width, marker);
    } else if (!layout->compact) {
        fprintf(out, "%*s", METER_SETTINGS_WIDTH, "");
    }
    if (layout->compact)
        fputc('\n', out);
    if (status) {
        unsigned width = METER_LEVEL_WIDTH + CHANNELS * layout->bar_width - 2;
        fprintf(out, "  %-*s", (int)width, status);
    } else {
        for (size_t ch = 0; ch < CHANNELS; ch++)
            meter_channel(out, ch, meter->latest[ch], layout->bar_width);
    }
    if (history) {
        unsigned recent_peak = 0;
        for (size_t slot = 0; slot < PEAK_HISTORY_SLOTS; slot++)
            recent_peak = SPA_MAX(recent_peak, history[slot]);
        fprintf(out, "  3s %+5.1f", meter_dbfs(recent_peak));
    }
    fputc('\n', out);
}

static void collect_peaks(struct peak_meter *meter)
{
    for (size_t ch = 0; ch < CHANNELS; ch++)
        meter->latest[ch] = atomic_exchange_explicit(&meter->peak[ch], 0,
                                                     memory_order_relaxed);
}

static void collect_meter_history(struct mixer *mixer, uint64_t expirations)
{
    size_t start = mixer->meters.peak_history_slot;
    size_t elapsed = SPA_MIN(expirations, (uint64_t)PEAK_HISTORY_SLOTS);
    for (size_t i = 0; i < mixer->n_inputs; i++) {
        struct input *input = &mixer->inputs[i];
        collect_peaks(&input->meter);
        for (size_t slot = 0; slot < elapsed; slot++)
            input->peak_history[(start + slot) % PEAK_HISTORY_SLOTS] = 0;
        /* A late refresh can only date the accumulated peak to the oldest
         * interval it covers. Don't keep it beyond that interval's lifetime. */
        if (expirations <= PEAK_HISTORY_SLOTS)
            input->peak_history[start] = SPA_MAX(input->meter.latest[LEFT], input->meter.latest[RIGHT]);
    }
    mixer->meters.peak_history_slot = (start + elapsed) % PEAK_HISTORY_SLOTS;
    collect_peaks(&mixer->meters.output);
}

static void spectrum_fft(struct spectrum *spectrum)
{
    double *real = spectrum->real, *imag = spectrum->imag;
    for (unsigned i = 1, j = 0; i < SPECTRUM_FFT_SIZE; i++) {
        unsigned bit = SPECTRUM_FFT_SIZE / 2;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            double value = real[i];
            real[i] = real[j];
            real[j] = value;
        }
    }
    for (unsigned width = 2; width <= SPECTRUM_FFT_SIZE; width *= 2) {
        unsigned half = width / 2;
        double angle = -2.0 * M_PI / width;
        double step_real = cos(angle), step_imag = sin(angle);
        for (unsigned start = 0; start < SPECTRUM_FFT_SIZE; start += width) {
            double wr = 1.0, wi = 0.0;
            for (unsigned i = start; i < start + half; i++) {
                unsigned j = i + half;
                double r = wr * real[j] - wi * imag[j];
                double v = wr * imag[j] + wi * real[j];
                real[j] = real[i] - r;
                imag[j] = imag[i] - v;
                real[i] += r;
                imag[i] += v;
                double previous = wr;
                wr = previous * step_real - wi * step_imag;
                wi = previous * step_imag + wi * step_real;
            }
        }
    }
}

static void update_spectrum(struct spectrum *spectrum, bool visible)
{
    if (!spectrum)
        return;
    unsigned end = atomic_load_explicit(&spectrum->written, memory_order_acquire);
    unsigned begin = atomic_load_explicit(&spectrum->released, memory_order_relaxed);
    unsigned frames = end - begin;
    memset(spectrum->power, 0, sizeof(spectrum->power));
    if (frames < SPECTRUM_FFT_SIZE)
        return;

    unsigned start = end - SPECTRUM_FFT_SIZE;
    unsigned rate = spectrum->audio[(end - 1) % SPECTRUM_BUFFER_SIZE].rate;
    if (visible && end != spectrum->displayed && rate > 80 &&
        spectrum->audio[start % SPECTRUM_BUFFER_SIZE].rate == rate) {
        const double scale = 4.0 / SPECTRUM_FFT_SIZE;  /* One-sided Hann amplitude. */
        for (size_t ch = 0; ch < CHANNELS; ch++) {
            memset(spectrum->imag, 0, sizeof(spectrum->imag));
            for (unsigned i = 0; i < SPECTRUM_FFT_SIZE; i++)
                spectrum->real[i] = spectrum->window[i] *
                    spectrum->audio[(start + i) % SPECTRUM_BUFFER_SIZE].samples[ch];
            spectrum_fft(spectrum);
            for (unsigned i = 1; i <= SPECTRUM_FFT_SIZE / 2; i++) {
                double r = spectrum->real[i] * scale, v = spectrum->imag[i] * scale;
                spectrum->power[i] = SPA_MAX(spectrum->power[i], r * r + v * v);
            }
        }
    }
    spectrum->displayed = end;
    if (rate > 80)
        spectrum->rate = rate;
    /* Keep the latest FFT window for the next refresh. The producer can
     * reuse older slots once we've finished reading them. */
    atomic_store_explicit(&spectrum->released, start, memory_order_release);
}

static void draw_spectrum(FILE *out, const struct spectrum *spectrum,
                          unsigned width, unsigned height, bool utf8)
{
    enum { FLOOR_DB = -90 };
    const double low = 40.0, high = SPA_MIN(20000.0, spectrum->rate * 0.5);
    double span = log(high / low);
    unsigned x_scale = utf8 ? 2 : 1, y_scale = utf8 ? 4 : 1;
    unsigned points = width * x_scale, levels = height * y_scale - 1;
    int trace[SPECTRUM_MAX_WIDTH * 2];
    for (unsigned x = 0; x < points; x++) {
        double left = low * exp(span * x / points);
        double right = low * exp(span * (x + 1) / points);
        double bins_per_hz = (double)SPECTRUM_FFT_SIZE / spectrum->rate;
        unsigned first = SPA_CLAMP((unsigned)ceil(left * bins_per_hz), 1U, SPECTRUM_FFT_SIZE / 2U);
        unsigned last = SPA_MIN((unsigned)floor(right * bins_per_hz), SPECTRUM_FFT_SIZE / 2U);
        double power = spectrum->power[first];
        if (last < first) {
            unsigned bin = SPA_CLAMP((unsigned)lround(sqrt(left * right) * bins_per_hz),
                                     1U, SPECTRUM_FFT_SIZE / 2U);
            power = spectrum->power[bin];
        }
        for (unsigned bin = first + 1; bin <= last; bin++)
            power = SPA_MAX(power, spectrum->power[bin]);
        double db = power > 0 ? 10.0 * log10(power) : -INFINITY;
        trace[x] = db < FLOOR_DB ? -1 : (int)lround(SPA_CLAMP(db / FLOOR_DB, 0.0, 1.0) * levels);
    }

    fputs("Output spectrum (dBFS)\n", out);
    for (unsigned row = 0; row < height; row++) {
        fprintf(out, "%3d |\033[33m", FLOOR_DB * (int)row / (int)(height - 1));
        for (unsigned column = 0; column < width; column++) {
            unsigned dots = 0;
            for (unsigned sub = 0; sub < x_scale; sub++) {
                unsigned x = column * x_scale + sub;
                int y = trace[x];
                if (y < 0)
                    continue;
                int previous = x ? trace[x - 1] : y;
                int next = x + 1 < points ? trace[x + 1] : y;
                int start = previous >= 0 ? (previous + y) / 2 : y;
                int end = next >= 0 ? (next + y) / 2 : y;
                int top = SPA_MIN(y, SPA_MIN(start, end));
                int bottom = SPA_MAX(y, SPA_MAX(start, end));
                static const unsigned braille[2][4] = {
                    { 1, 2, 4, 64 }, { 8, 16, 32, 128 },
                };
                for (unsigned dot = 0; dot < y_scale; dot++) {
                    int pos = (int)(row * y_scale + dot);
                    if (pos >= top && pos <= bottom)
                        dots |= braille[sub][dot];
                }
            }
            if (utf8 && dots)
                fprintf(out, "\xe2%c%c", 0xa0 | (dots >> 6), 0x80 | (dots & 0x3f));
            else
                fputc(dots ? '*' : ' ', out);
        }
        fputs("\033[0m\n", out);
    }

    static const unsigned frequencies[] = { 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000 };
    char axis[SPECTRUM_MAX_WIDTH + 1];
    memset(axis, ' ', width);
    axis[width] = '\0';
    unsigned end = 0;
    for (size_t i = 0; i < SPA_N_ELEMENTS(frequencies) && frequencies[i] <= high; i++) {
        unsigned hz = frequencies[i];
        char label[8];
        int length = hz < 1000 ? snprintf(label, sizeof(label), "%u", hz) :
                                snprintf(label, sizeof(label), "%uk", hz / 1000);
        int center = (int)lround(log(hz / low) / span * (width - 1));
        unsigned start = (unsigned)SPA_CLAMP(center - length / 2, 0, (int)width - length);
        if (start < end)
            continue;
        memcpy(axis + start, label, (size_t)length);
        end = start + (unsigned)length + 1;
    }
    fprintf(out, " Hz  %s\n", axis);
}

static void draw_meters(void *data, uint64_t expirations)
{
    struct mixer *mixer = data;
    struct meter_display *display = &mixer->meters;
    collect_meter_history(mixer, expirations);
    if (!mixer->published) {
        update_spectrum(display->spectrum, false);
        return;
    }
    pid_t foreground = tcgetpgrp(STDERR_FILENO);
    if (foreground > 0 && foreground != getpgrp()) {
        update_spectrum(display->spectrum, false);
        return;
    }

    struct winsize size = {0};
    ioctl(STDERR_FILENO, TIOCGWINSZ, &size);
    unsigned columns = size.ws_col ? size.ws_col : 80;
    unsigned rows = size.ws_row ? size.ws_row : 24;
    char *frame = NULL;
    size_t frame_size = 0;
    FILE *out = open_memstream(&frame, &frame_size);
    if (!out)
        return;
    if (!display->open) {
        open_keyboard(mixer);
        fputs("\033[?1049h", out);
    }
    fputs("\033[H\033[J", out);

    unsigned controls = atomic_load_explicit(&display->controls, memory_order_relaxed);
    unsigned visible = 0, spectrum_height = 0;
    struct meter_layout layout = {
        .name_width = SPA_CLAMP(columns / 3, 8U, 24U),
        .compact = columns < 58,
    };
    unsigned reserved_rows = (layout.compact ? 11 : 10) + mixer->has_monitors;
    unsigned rows_per_input = layout.compact ? 2 : 1;
    if (columns >= 36 && rows >= reserved_rows + rows_per_input) {
        unsigned available = rows - reserved_rows;
        if (display->spectrum && available >= rows_per_input + 5) {
            unsigned input_rows = SPA_MIN(mixer->n_inputs, (available - 5) / rows_per_input) *
                                  rows_per_input;
            spectrum_height = SPA_MIN(8U, available - input_rows - 2);
            available -= spectrum_height + 2;
        }
        visible = available / rows_per_input;
        unsigned level_width = METER_LEVEL_WIDTH + METER_HISTORY_WIDTH + 1;
        if (!layout.compact) {
            level_width += METER_SETTINGS_WIDTH;
            layout.name_width = SPA_MIN(layout.name_width, columns - level_width);
            level_width += layout.name_width;
        }
        layout.bar_width = SPA_MIN((columns - level_width) / 2, 40U);
        fputs("\033[1mLiveMix  /  ", out);
        meter_text(out, mixer->name, columns - 13, false);
        fprintf(out, "\033[0m\nStereo dBFS / HPF 200 Hz %s%s\n\n",
                controls & MIC_HIGH_PASS_ENABLED ? "on" : "off",
                display->keyboard ? " [*]" : "");
    } else {
        meter_text(out, "Resize terminal to view meters", columns - 1, false);
    }
    update_spectrum(display->spectrum, spectrum_height > 0);

    for (size_t i = 0; i < mixer->n_inputs && i < visible; i++) {
        struct input *input = &mixer->inputs[i];
        unsigned shortcut = display->keyboard && i < INPUT_SHORTCUTS ? (unsigned)i + 1 : 0;
        bool muted = input_muted(controls, i);
        unsigned target = muted ? 0U : METER_SCALE;
        bool fade_enabled = input_fades(controls, i);
        unsigned volume = fade_enabled ?
            atomic_load_explicit(&input->displayed_volume, memory_order_relaxed) : target;
        bool fading = volume != target;
        double gain = read_atomic_float(&input->target_gain_bits);
        unsigned percentage = (volume * 100U + METER_SCALE / 2U) / METER_SCALE;
        if (volume > 0 && volume < METER_SCALE)
            percentage = SPA_CLAMP(percentage, 1U, 99U);
        char gain_marker[16];
        const char *marker = NULL;
        if (fading) {
            marker = muted ? "[fade out]" : "[fade in]";
        } else if (input->gain_offset_db) {
            snprintf(gain_marker, sizeof(gain_marker), "[%+d]", input->gain_offset_db);
            marker = gain_marker;
        }
        const char *status = muted && !fading ? "muted" :
                             input->found ? NULL : "waiting for source";
        meter_row(out, input->name, &input->meter,
                  shortcut, status, marker, (int)percentage, gain,
                  input->peak_history, &layout);
    }
    unsigned duck = atomic_exchange_explicit(&display->duck_gain, METER_SCALE,
                                             memory_order_relaxed);
    unsigned reduction = atomic_exchange_explicit(&display->limiter_reduction, 0,
                                                  memory_order_relaxed);
    if (visible) {
        if (mixer->n_inputs > visible)
            fprintf(out, "  %zu more inputs\n", mixer->n_inputs - visible);
        /* Show reductions of about 0.09 dB or greater since the last refresh. */
        const char *limiter_marker = reduction >= METER_SCALE / 100 ? "LIMITER" : NULL;
        meter_row(out, "Output", &display->output, 0, NULL, limiter_marker, -1, 0.0,
                  NULL, &layout);
        if (spectrum_height)
            draw_spectrum(out, display->spectrum, SPA_MIN(columns - 7, (unsigned)SPECTRUM_MAX_WIDTH),
                          spectrum_height, display->utf8);
        fputc('\n', out);
        if (mixer->has_monitors) {
            double monitor_db = 20.0 * log10(read_atomic_float(&display->monitor_gain_bits));
            fputs("Desktop limiter  ", out);
            if (monitor_db <= -0.05)
                fprintf(out, "\033[33m%.1f dB\033[0m\n", monitor_db);
            else
                fputs("0.0 dB\n", out);
        }
        double duck_db = duck ? 20.0 * log10((double)duck / METER_SCALE) : 0.0;
        fprintf(out, "%s  %s  %+.1f dB  %s %d dBFS\n",
                layout.compact ? "Duck" : "Desktop ducking",
                controls & DUCKING_DISABLED ? "off" : "on",
                duck_db > -0.05 ? 0.0 : duck_db,
                layout.compact ? "at" : "threshold", mixer->duck_threshold_dbfs);
        fprintf(out, "Music playback  %s%s\n",
                mixer->processed ? (spa_list_is_empty(&mixer->playback) ?
                    "waiting for playback links" : "processed") : "original",
                display->keyboard ? "  [Space]" : "");
        const char *help = display->keyboard ?
            "1-9 mute  azertyuio fade  qwsxdcfvgbhnj,k;l: gain  ! duck  p/m threshold  ^C" :
                                               "Ctrl+C to exit";
        meter_text(out, help, columns - 1, false);
        if (display->notice[0]) {
            fputc('\n', out);
            meter_text(out, display->notice, columns - 1, false);
        }
    }
    if (fclose(out) == 0) {
        fwrite(frame, 1, frame_size, stderr);
        fflush(stderr);
        display->open = true;
    }
    free(frame);
}

static void suspend_meters(void *data, int signal_number)
{
    struct mixer *mixer = data;
    (void)signal_number;
    close_meter_screen(mixer);
    raise(SIGSTOP);
}

static void setup_meters(struct mixer *mixer)
{
    const char *term = getenv("TERM");
    if (!isatty(STDERR_FILENO) || !term || !term[0] || spa_streq(term, "dumb") ||
        !atomic_is_lock_free(&mixer->meters.duck_gain))
        return;

    struct spa_source *timer = pw_loop_add_timer(mixer->loop, draw_meters, mixer);
    if (!timer)
        return;
    struct timespec interval = { .tv_nsec = METER_REFRESH_MS * SPA_NSEC_PER_MSEC };
    struct timespec first = interval;
    if (pw_loop_update_timer(mixer->loop, timer, &first, &interval, false) < 0) {
        pw_loop_destroy_source(mixer->loop, timer);
        return;
    }
    pw_loop_add_signal(mixer->loop, SIGTSTP, suspend_meters, mixer);

    atomic_init(&mixer->meters.duck_gain, METER_SCALE);
    atomic_init(&mixer->meters.monitor_gain_bits, float_to_bits(1.0f));
    atomic_init(&mixer->meters.limiter_reduction, 0);
    atomic_init(&mixer->meters.controls, mixer->mic_high_pass ? MIC_HIGH_PASS_ENABLED : 0);
    setlocale(LC_CTYPE, "");
    mixer->meters.utf8 = spa_streq(nl_langinfo(CODESET), "UTF-8");
    struct spectrum *spectrum = calloc(1, sizeof(*spectrum));
    if (spectrum) {
        atomic_init(&spectrum->written, 0);
        atomic_init(&spectrum->released, 0);
        spectrum->rate = 48000;
        for (unsigned i = 0; i < SPECTRUM_FFT_SIZE; i++)
            spectrum->window[i] = 0.5 - 0.5 * cos(2.0 * M_PI * i / SPECTRUM_FFT_SIZE);
        mixer->meters.spectrum = spectrum;
    }
    for (size_t i = 0; i < mixer->n_inputs; i++)
        atomic_init(&mixer->inputs[i].displayed_volume, METER_SCALE);
    for (size_t ch = 0; ch < CHANNELS; ch++) {
        atomic_init(&mixer->meters.output.peak[ch], 0);
        for (size_t i = 0; i < mixer->n_inputs; i++)
            atomic_init(&mixer->inputs[i].meter.peak[ch], 0);
    }
    mixer->meters.enabled = true;
}

static int run_mixer(struct mixer *mixer)
{
    atomic_init(&mixer->duck_threshold_power_bits, 0);
    set_duck_threshold(mixer, DEFAULT_DUCK_THRESHOLD_DBFS);
    mixer->main_loop = pw_main_loop_new(NULL);
    if (!mixer->main_loop)
        return -errno;
    mixer->loop = pw_main_loop_get_loop(mixer->main_loop);

    if (!pw_loop_add_signal(mixer->loop, SIGINT, on_signal, mixer) ||
        !pw_loop_add_signal(mixer->loop, SIGTERM, on_signal, mixer))
        return -errno;
    mixer->graph_changed = pw_loop_add_event(mixer->loop, reconcile, mixer);
    if (!mixer->graph_changed)
        return -errno;
    mixer->link_retry = pw_loop_add_timer(mixer->loop, retry_links, mixer);
    if (!mixer->link_retry)
        return -errno;

    mixer->context = pw_context_new(mixer->loop, NULL, 0);
    if (!mixer->context)
        return -errno;
    mixer->core = pw_context_connect(mixer->context, NULL, 0);
    if (!mixer->core)
        return -errno;
    pw_core_add_listener(mixer->core, &mixer->core_listener, &core_events, mixer);
    mixer->registry = pw_core_get_registry(mixer->core, PW_VERSION_REGISTRY, 0);
    if (!mixer->registry)
        return -errno;
    pw_registry_add_listener(mixer->registry, &mixer->registry_listener, &registry_events, mixer);

    setup_meters(mixer);
    mixer->startup_seq = pw_core_sync(mixer->core, PW_ID_CORE, 0);
    return mixer->startup_seq < 0 ? mixer->startup_seq : pw_main_loop_run(mixer->main_loop);
}

static void destroy_mixer(struct mixer *mixer)
{
    struct playback_connection *connection, *next_connection;
    spa_list_for_each_safe(connection, next_connection, &mixer->playback, entry)
        remove_playback(connection);
    for (size_t ch = 0; ch < CHANNELS; ch++)
        destroy_link(&mixer->output_routes[ch]);
    for (size_t i = 0; i < mixer->n_inputs; i++) {
        for (size_t ch = 0; ch < CHANNELS; ch++)
            destroy_link(&mixer->inputs[i].routes[ch]);
    }
    if (mixer->filter) {
        spa_hook_remove(&mixer->filter_listener);
        pw_filter_destroy(mixer->filter);
    }
    free(mixer->meters.spectrum);
    if (mixer->registry)
        pw_proxy_destroy((struct pw_proxy *)mixer->registry);
    if (mixer->virtual_mic) {
        spa_hook_remove(&mixer->virtual_mic_listener);
        pw_proxy_destroy(mixer->virtual_mic);
    }
    if (mixer->core)
        pw_core_disconnect(mixer->core);
    if (mixer->context)
        pw_context_destroy(mixer->context);
    if (mixer->main_loop)
        pw_main_loop_destroy(mixer->main_loop);

    struct graph_object *object, *next;
    spa_list_for_each_safe(object, next, &mixer->nodes, entry)
        remove_object(object);
    spa_list_for_each_safe(object, next, &mixer->ports, entry)
        remove_object(object);
    spa_list_for_each_safe(object, next, &mixer->links, entry)
        remove_object(object);
}

static void usage(FILE *out)
{
    fputs("Usage: livemix [-o NAME] [--mic-high-pass] [SOURCE[=GAIN] ...]\n"
          "Mix PipeWire sources into a stereo virtual microphone.\n"
          "Defaults: -o to-caller mic01-processed mic02-processed from-desktop.monitor\n"
          "GAIN is a non-negative linear multiplier or a dB value (e.g. +12dB).\n"
          "The default gain is 1 (0 dB).\n"
          "--mic-high-pass starts the 200 Hz mic filter enabled. * toggles it live.\n"
          ".monitor inputs and sources prefixed with music: form the music mix.\n"
          "The music mix is limited to -16 dBFS and ducks by up to 16 dB above -33 dBFS mic activity.\n"
          "Space switches playback between the original and processed music routes.\n"
          "Terminal controls: 1-9 mute, azertyuio fade over 6 seconds.\n"
          "Gain +/-3 dB: qw sx dc fv gb hn j, k; l: for inputs 1-9. ! toggles ducking.\n"
          "p raises the ducking threshold by 3 dB and m lowers it by 3 dB.\n", out);
}

static int parse_input(struct input *input, const char *arg, const char *output)
{
    if (spa_strstartswith(arg, music_input_prefix)) {
        input->is_music = true;
        arg += sizeof(music_input_prefix) - 1;
    }
    const char *equal = strrchr(arg, '=');
    size_t length = equal ? (size_t)(equal - arg) : strlen(arg);
    if (length == 0 || (strlen(output) == length && strncmp(arg, output, length) == 0))
        return -EINVAL;

    float gain = 1.0f;
    if (equal) {
        char *end;
        errno = 0;
        gain = strtof(equal + 1, &end);
        if (errno || end == equal + 1 || !isfinite(gain))
            return -EINVAL;
        if (spa_streq(end, "dB")) {
            gain = powf(10.0f, gain / 20.0f);
            if (!isfinite(gain))
                return -EINVAL;
        } else if (*end || gain < 0.0f) {
            return -EINVAL;
        }
    }
    input->name = strndup(arg, length);
    if (!input->name)
        return -ENOMEM;
    size_t suffix_length = sizeof(monitor_suffix) - 1;
    if (length > suffix_length && strcmp(input->name + length - suffix_length,
                                          monitor_suffix) == 0)
        input->sink_name_length = length - suffix_length;
    input->is_music |= input->sink_name_length > 0;
    input->gain = gain;
    input->current_gain = gain;
    atomic_init(&input->target_gain_bits, float_to_bits(gain));
    input->volume = 1.0;
    return 0;
}

static int lock_instance(void)
{
    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    char default_dir[64];
    if (!runtime_dir || !runtime_dir[0]) {
        snprintf(default_dir, sizeof(default_dir), "/run/user/%lu", (unsigned long)getuid());
        runtime_dir = default_dir;
    }

    int dir = open(runtime_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0)
        return -errno;
    int lock = openat(dir, "livemix.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    int open_error = errno;
    close(dir);
    if (lock < 0)
        return -open_error;

    if (flock(lock, LOCK_EX | LOCK_NB) < 0) {
        int error = errno;
        close(lock);
        return -error;
    }
    /* Keep the file in place so all contenders continue locking the same inode. */
    return lock;
}

int main(int argc, char *argv[])
{
    struct mixer mixer = { .name = "to-caller", .output_node = SPA_ID_INVALID };
    const struct option options[] = {
        { "output", required_argument, NULL, 'o' },
        { "mic-high-pass", no_argument, NULL, 'H' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    int option;
    while ((option = getopt_long(argc, argv, "o:Hh", options, NULL)) != -1) {
        switch (option) {
        case 'o':
            mixer.name = optarg;
            break;
        case 'H':
            mixer.mic_high_pass = true;
            break;
        case 'h':
            usage(stdout);
            return EXIT_SUCCESS;
        default:
            usage(stderr);
            return EXIT_FAILURE;
        }
    }
    if (mixer.name[0] == '\0') {
        fprintf(stderr, "livemix: output name cannot be empty\n");
        return EXIT_FAILURE;
    }

    char *defaults[] = { "mic01-processed", "mic02-processed", "from-desktop.monitor" };
    char **args = optind == argc ? defaults : &argv[optind];
    mixer.n_inputs = optind == argc ? SPA_N_ELEMENTS(defaults) : (size_t)(argc - optind);
    mixer.inputs = calloc(mixer.n_inputs, sizeof(*mixer.inputs));
    if (!mixer.inputs) {
        perror("livemix");
        return EXIT_FAILURE;
    }

    for (size_t i = 0; i < mixer.n_inputs; i++) {
        int result = parse_input(&mixer.inputs[i], args[i], mixer.name);
        if (result < 0) {
            fprintf(stderr, "livemix: input '%s': %s\n", args[i], spa_strerror(result));
            mixer.status = EXIT_FAILURE;
            goto done;
        }
        mixer.has_monitors |= mixer.inputs[i].is_music;
    }

    int lock = lock_instance();
    if (lock < 0) {
        if (lock == -EWOULDBLOCK)
            fprintf(stderr, "livemix: another LiveMix instance is already running\n");
        else
            fprintf(stderr, "livemix: could not acquire instance lock: %s\n", spa_strerror(lock));
        mixer.status = EXIT_FAILURE;
        goto done;
    }

    spa_list_init(&mixer.nodes);
    spa_list_init(&mixer.ports);
    spa_list_init(&mixer.links);
    spa_list_init(&mixer.playback);
    pw_init(NULL, NULL);
    int result = run_mixer(&mixer);
    close_meter_screen(&mixer);
    if (result < 0) {
        fprintf(stderr, "livemix: could not run PipeWire mixer: %s\n", spa_strerror(result));
        mixer.status = EXIT_FAILURE;
    }
    destroy_mixer(&mixer);
    pw_deinit();
    close(lock);

done:
    for (size_t i = 0; i < mixer.n_inputs; i++)
        free(mixer.inputs[i].name);
    free(mixer.inputs);
    return mixer.status;
}
