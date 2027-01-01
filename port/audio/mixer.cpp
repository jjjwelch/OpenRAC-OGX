// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "audio/mixer.h"
#if defined(OPENRAC_XBOX)
#include "openrac/xbox_audio.h"
#endif

#include <algorithm>
#include <cmath>

#include "assets/bytes.h"
#include "assets/sound/adpcm.h"

namespace openrac::audio {

namespace {

// The envelope's full scale in the fields' own steps.
constexpr float kFullSteps = 32767.0f;
// An exponential release or sustain fall this far down is silence (-90 dB), where the fields'
// integer steps reached 0.
constexpr float kSilent = 1.0f / 32768.0f;
// An exponential rise slows to a quarter above this level.
constexpr float kRiseKnee = 0x6000 / kFullSteps;

// A phase's (shift, step) pair, as the fields give it, as a rate a second: the level moves by
// step * 2^(11 - shift) steps of full scale every frame; an exponential fall moves by that much
// times the level, so it falls by that fraction a frame.
EnvelopeSegment segment(bool exponential, bool decreasing, int shift, int step) {
    const double steps =
        std::min(std::abs(step) * std::exp2(11.0 - static_cast<double>(shift)), 32768.0);
    EnvelopeSegment s;

    s.exponential = exponential;

    // An exponential fall loses steps / 32768 of the level a frame: as a rate, the natural log of
    // what is kept, a second. Anything else moves a share of full scale a second.
    if (exponential && decreasing) {
        const double kept = 1.0 - std::min(steps / 32768.0, 0.999);

        s.rate = static_cast<float>(-std::log(kept) * kOutputRate);
    } else {
        s.rate = static_cast<float>(steps / kFullSteps * kOutputRate);
    }

    return s;
}

}  // namespace

PcmData decode_sample(std::span<const std::uint8_t> adpcm, std::size_t offset) {
    // Sample data the decoder refuses (an AssetError) gives no sample, nullptr.
    try {
        const assets::SampleExtent extent = assets::sample_extent(adpcm, offset);
        auto out = std::make_shared<PcmSample>();

        out->frames = assets::decode_extent(adpcm, extent);

        out->looped = extent.looped;
        out->loop_start = extent.loop_start.value_or(0) * assets::kAdpcmFrameSamples;
#if defined(OPENRAC_XBOX)
        // Encoded again for the Xbox's sound chip; the decoded frames go (some 6 MB a level).
        out->length = out->frames.size();
        if (!out->frames.empty()
            && openrac_xbox_sfx_encode(out->frames.data(), static_cast<std::uint32_t>(out->frames.size()),
                                       static_cast<std::uint32_t>(out->loop_start), out->looped ? 1 : 0,
                                       &out->xbox, &out->xbox_bytes, &out->xbox_loop_start, &out->xbox_loop_bytes)) {
            std::vector<std::int16_t>().swap(out->frames);
        }
#endif
        return out;
    } catch (const assets::AssetError&) {
        return nullptr;
    }
}

EnvelopeShape envelope_shape(std::uint16_t adsr1, std::uint16_t adsr2) {
    const std::uint32_t r = static_cast<std::uint32_t>(adsr2) << 16 | adsr1;

    auto bits = [r](unsigned pos, unsigned n) {
        return static_cast<int>((r >> pos) & ((1u << n) - 1));
    };

    EnvelopeShape shape;

    shape.attack = segment(bits(15, 1) != 0, false, bits(10, 5), 7 - bits(8, 2));
    shape.decay = segment(true, true, bits(4, 4), -8);
    shape.sustain_level = std::min(static_cast<float>((bits(0, 4) + 1) << 11) / kFullSteps, 1.0f);
    const bool sustain_falls = bits(30, 1) != 0;
    const int s = bits(22, 2);

    shape.sustain =
        segment(bits(31, 1) != 0, sustain_falls, bits(24, 5), sustain_falls ? -8 + s : 7 - s);
    shape.sustain_rises = !sustain_falls;
    shape.release = segment(bits(21, 1) != 0, true, bits(16, 5), -8);

    return shape;
}

// ---- The envelope ----

void Envelope::attack(const EnvelopeShape& shape) {
    m_shape = shape;
    m_level = 0.0f;
    enter(EnvelopePhase::Attack);
}

void Envelope::release() {
    // A voice that has already stopped has nothing to release.
    if (m_phase == EnvelopePhase::Stopped) {
        return;
    }

    enter(EnvelopePhase::Release);
}

void Envelope::stop() {
    m_phase = EnvelopePhase::Stopped;
    m_level = 0.0f;
}

void Envelope::enter(EnvelopePhase phase) {
    m_phase = phase;
    const EnvelopeSegment* seg = nullptr;
    bool falls = true;

    // Each phase has its own segment and direction.
    switch (phase) {
        case EnvelopePhase::Attack:
            seg = &m_shape.attack;
            falls = false;
            break;
        case EnvelopePhase::Decay:
            seg = &m_shape.decay;
            break;
        case EnvelopePhase::Sustain:
            seg = &m_shape.sustain;
            falls = !m_shape.sustain_rises;
            break;
        case EnvelopePhase::Release:
            seg = &m_shape.release;
            break;
        case EnvelopePhase::Stopped:
            return;
    }

    const float per_frame = seg->rate / static_cast<float>(kOutputRate);

    m_factor = 1.0f;
    m_step = 0.0f;
    m_slows = seg->exponential && !falls;

    // An exponential fall multiplies; everything else adds.
    if (seg->exponential && falls) {
        m_factor = std::exp(-per_frame);
    } else {
        m_step = falls ? -per_frame : per_frame;
    }
}

void Envelope::run() {
    // Stopped: nothing moves.
    if (m_phase == EnvelopePhase::Stopped) {
        return;
    }

    // An exponential rise slows to a quarter above the knee.
    const bool slowed = m_slows && m_level > kRiseKnee;

    m_level = m_level * m_factor + (slowed ? m_step * 0.25f : m_step);

    // Each phase ends where its target is crossed; a sustain that does not fall to silence holds
    // until the key off.
    switch (m_phase) {
        case EnvelopePhase::Attack:
            // Full level reached: hold it there and go on to the decay.
            if (m_level >= 1.0f) {
                m_level = 1.0f;
                enter(EnvelopePhase::Decay);
            }

            break;
        case EnvelopePhase::Decay:
            // The level the step reached is kept, under the target if it went past: a tone with a
            // fast decay to a high sustain level sounds as loud as it did on the console.
            if (m_level <= m_shape.sustain_level) {
                enter(EnvelopePhase::Sustain);
            }

            break;
        case EnvelopePhase::Sustain:
            m_level = std::clamp(m_level, 0.0f, 1.0f);

            // Fallen to silence: the voice ends, as the library frees a voice whose envelope reads
            // 0 (seen in 989snd's tick). A looped tone would otherwise hold its voice for good.
            if (!m_shape.sustain_rises && m_level <= kSilent) {
                stop();
            }

            break;
        case EnvelopePhase::Release:
            // Released down to silence: the voice ends.
            if (m_level <= kSilent) {
                stop();
            }

            break;
        case EnvelopePhase::Stopped:
            break;
    }
}

// ---- A voice ----

#if defined(OPENRAC_XBOX)
PcmSample::~PcmSample() {
    openrac_xbox_sfx_free(xbox);
}
#endif

void Voice::key_on(PcmData sample, float speed, const EnvelopeShape& shape) {
    m_sample = std::move(sample);
    m_position = 0.0;
    set_speed(speed);
    m_reverb = false;
    ++m_generation;
#if defined(OPENRAC_XBOX)
    m_hw_runs_out = false;
#endif
    m_envelope.attack(shape);

    // Nothing to play: the voice ends at once.
#if defined(OPENRAC_XBOX)
    if (!m_sample || m_sample->length == 0) {
#else
    if (!m_sample || m_sample->frames.empty()) {
#endif
        m_envelope.stop();
    }
}

#if defined(OPENRAC_XBOX)
void Voice::advance(std::size_t frames) {
    // Stopped, or paused (speed 0: the envelope held as well), nothing moves.
    if (m_envelope.phase() == EnvelopePhase::Stopped || m_speed == 0.0f || !m_sample) {
        return;
    }
    for (std::size_t k = 0; k < frames && m_envelope.phase() != EnvelopePhase::Stopped; ++k) {
        m_envelope.run();
    }
    m_position += static_cast<double>(m_speed) * static_cast<double>(frames);
    const auto n = static_cast<double>(m_sample->length);
    if (m_position >= n) {
        // As run(): a loop wraps, a sample that does not loop ends the voice.
        if (m_sample->looped) {
            const auto start = static_cast<double>(m_sample->loop_start);
            const double span = std::max(n - start, 1.0);
            m_position = start + std::fmod(m_position - n, span);
        } else {
            m_envelope.stop();
            m_hw_runs_out = true;
        }
    }
}

void Voice::sync_hardware(int slot) {
    const bool want = active() && m_sample && m_sample->xbox != nullptr;
    if (!want) {
        // The chip starts a sample some milliseconds after the books do: one that ends by itself is
        // left to, or its end was cut off.
        if (m_hw_on && m_hw_runs_out && m_hw_generation == m_generation && openrac_xbox_sfx_playing(slot)) {
            return;
        }
        if (m_hw_on) {
            openrac_xbox_sfx_stop(slot);
            m_hw_on = false;
        }
        m_hw_sample.reset();  // the chip has let go of it
        return;
    }
    // Not-a-number from upstream (boot70's level mix was all NaN) is silence, not a fault.
    auto clean = [](float v) { return std::isfinite(v) && v > 0.0f ? v : 0.0f; };
    float level = clean(m_envelope.level());
    // The chip is set only every few milliseconds, and a click's attack is shorter: the level the
    // attack reaches in the next 10 ms, or the click starts too quietly or, set late, stays so.
    if (m_envelope.phase() == EnvelopePhase::Attack) {
        Envelope ahead = m_envelope;
        for (std::size_t k = 0; k < static_cast<std::size_t>(kOutputRate) / 100 && ahead.phase() == EnvelopePhase::Attack; ++k) {
            ahead.run();
        }
        level = std::max(level, clean(ahead.level()));
    }
    // Below zero: that side upside down (a sound behind).
    const float left = (std::isfinite(m_gain[0]) ? m_gain[0] : 0.0f) * level;
    const float right = (std::isfinite(m_gain[1]) ? m_gain[1] : 0.0f) * level;
    const float speed = std::isfinite(m_speed) ? m_speed : 0.0f;
    if (!m_hw_on || m_hw_generation != m_generation) {
        openrac_xbox_sfx_play(slot, m_sample->xbox, m_sample->xbox_bytes, m_sample->xbox_loop_start,
                              m_sample->xbox_loop_bytes, m_sample->looped ? 1 : 0, speed, left, right);
        m_hw_sample = m_sample;  // the old one goes now the chip plays this one
        m_hw_on = true;
        m_hw_generation = m_generation;
    } else {
        openrac_xbox_sfx_set(slot, speed, left, right);
    }
}

void Voice::send_wet(std::span<std::array<float, 2>> send, bool fresh) {
    if (!active() || !m_sample || m_sample->xbox == nullptr || m_speed <= 0.0f) {
        return;
    }
    const PcmSample& s = *m_sample;
    const float level = m_envelope.level();
    const std::array<float, 2> to{
        std::isfinite(m_gain[0]) ? m_gain[0] * level : 0.0f, std::isfinite(m_gain[1]) ? m_gain[1] * level : 0.0f
    };

    // Another key on since the last time: from the sample's start, or, when the reverb comes on in
    // the middle of it, from where the books are (the chip's copy begins with up to a block of
    // silence, which puts its loop on a block: sfx_xbox.c).
    if (fresh || m_wet_generation != m_generation) {
        const std::size_t silence = s.looped ? (64 - s.loop_start % 64) % 64 : 0;
        m_wet_position = fresh ? static_cast<double>(silence) + m_position : 0.0;
        m_wet_generation = m_generation;
        m_wet_block = ~0u;
        m_wet_gain = to;
    }

    const double end = static_cast<double>(s.xbox_bytes / 36 * 64);
    const double loop = static_cast<double>(s.xbox_loop_bytes / 36 * 64);
    const double step = 2.0 * static_cast<double>(m_speed);
    const float each = 1.0f / static_cast<float>(send.size());
    const std::array<float, 2> by{(to[0] - m_wet_gain[0]) * each, (to[1] - m_wet_gain[1]) * each};
    std::array<float, 2> gain = m_wet_gain;

    m_wet_gain = to;
    // Too quiet to be heard in a tail: only the place moves on.
    if (std::max({std::abs(gain[0]), std::abs(gain[1]), std::abs(to[0]), std::abs(to[1])}) < 0.0005f) {
        m_wet_position += step * static_cast<double>(send.size());
        if (m_wet_position >= end && s.looped && loop > 0.0) {
            m_wet_position = end - loop + std::fmod(m_wet_position - end, loop);
        }
        return;
    }
    for (std::array<float, 2>& out : send) {
        if (m_wet_position >= end) {
            if (!s.looped || loop <= 0.0) {
                break;
            }
            m_wet_position = end - loop + std::fmod(m_wet_position - end, loop);
        }
        const auto at = static_cast<std::uint32_t>(m_wet_position);
        const std::uint32_t block = at / 64;

        if (block != m_wet_block) {
            openrac_xbox_sfx_decode(static_cast<const std::uint8_t*>(s.xbox) + block * 36, m_wet_samples.data());
            m_wet_block = block;
        }
        // Between two of the block's samples; at its last, that one (the send is dull anyway).
        const std::uint32_t k = at % 64;
        const float t = static_cast<float>(m_wet_position - static_cast<double>(at));
        const float a = m_wet_samples[k];
        const float v = (a + (static_cast<float>(m_wet_samples[k < 63 ? k + 1 : k]) - a) * t) * (1.0f / 32768.0f);

        out[0] += v * gain[0];
        out[1] += v * gain[1];
        gain[0] += by[0];
        gain[1] += by[1];
        m_wet_position += step;
    }
}

void Mixer::render_wet(std::span<float> interleaved) {
    if (!m_reverb.active()) {
        m_wet_on = false;
        return;
    }
    m_wet_send.assign(interleaved.size() / 4, {0.0f, 0.0f});
    for (Voice& v : m_voices) {
        if (v.reverb()) {
            v.send_wet(m_wet_send, !m_wet_on);
        }
    }
    m_wet_on = true;
    // One step of the reverb for two frames.
    for (std::size_t i = 0; i < m_wet_send.size(); ++i) {
        const auto wet = m_reverb.run(m_wet_send[i]);

        interleaved[i * 4] += wet[0];
        interleaved[i * 4 + 1] += wet[1];
        interleaved[i * 4 + 2] += wet[0];
        interleaved[i * 4 + 3] += wet[1];
    }
}

void Mixer::advance(std::size_t frames) {
    for (Voice& v : m_voices) {
        v.advance(frames);
    }
}

void Mixer::sync_hardware() {
    for (std::size_t i = 0; i < m_voices.size(); ++i) {
        m_voices[i].sync_hardware(static_cast<int>(i));
    }
    openrac_xbox_sfx_commit();
}
#endif

void Voice::set_speed(float speed) {
    m_speed = std::clamp(speed, 0.0f, kMaxSpeed);
}

float Voice::at(std::ptrdiff_t i) const {
    const std::vector<std::int16_t>& f = m_sample->frames;
    const auto n = static_cast<std::ptrdiff_t>(f.size());

    // Before the first frame there was nothing.
    if (i < 0) {
        return 0.0f;
    }

    // Past the end: the loop's frames again, or silence.
    if (i >= n) {
        // A sample that does not loop is silent past its end.
        if (!m_sample->looped) {
            return 0.0f;
        }

        const auto start = static_cast<std::ptrdiff_t>(m_sample->loop_start);

        i = start + (i - n) % std::max<std::ptrdiff_t>(n - start, 1);
    }

    return static_cast<float>(f[static_cast<std::size_t>(i)]) / 32768.0f;
}

std::array<float, 2> Voice::run() {
    // A stopped or paused voice outputs silence. Pausing holds the envelope as well as the sample,
    // so an attack or release resumes at the same level after the output has kept mixing.
    if (m_envelope.phase() == EnvelopePhase::Stopped || m_speed == 0.0f) {
        return {0.0f, 0.0f};
    }

    // Cubic Hermite (Catmull-Rom) through the four frames around the position.
    const auto i = static_cast<std::ptrdiff_t>(m_position);
    const auto t = static_cast<float>(m_position - static_cast<double>(i));
    const float p0 = at(i - 1);
    const float p1 = at(i);
    const float p2 = at(i + 1);
    const float p3 = at(i + 2);
    const float c1 = 0.5f * (p2 - p0);
    const float c2 = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
    const float c3 = 0.5f * (p3 - p0) + 1.5f * (p1 - p2);
    const float sample = ((c3 * t + c2) * t + c1) * t + p1;
    const float s = sample * m_envelope.level();

    m_envelope.run();
    m_position += static_cast<double>(m_speed);
    const auto n = static_cast<double>(m_sample->frames.size());

    // The end of the sample: back to its loop start, or the voice ends.
    if (m_position >= n) {
        // A looped sample wraps back into its loop; one that does not loop stops its envelope.
        if (m_sample->looped) {
            const auto start = static_cast<double>(m_sample->loop_start);
            const double span = std::max(n - start, 1.0);

            m_position = start + std::fmod(m_position - n, span);
        } else {
            m_envelope.stop();
        }
    }

    return {s * m_gain[0], s * m_gain[1]};
}

// ---- The mix ----

Mixer::Mixer(std::size_t voices) : m_voices(voices) {}

std::array<float, 2> Mixer::mix() {
    std::array<float, 2> out{};
    std::array<float, 2> send{};

    // Every voice that plays adds to the dry sum, and those flagged for reverb to the send.
    for (Voice& v : m_voices) {
        // A stopped voice adds nothing.
        if (!v.active()) {
            continue;
        }

        const auto [l, r] = v.run();
        out[0] += l;
        out[1] += r;

        // Voices flagged for reverb also feed the reverb send.
        if (v.reverb()) {
            send[0] += l;
            send[1] += r;
        }
    }

    // The reverb is added only when an effect is set, so that unused effects cost nothing.
    if (m_reverb.active()) {
        const auto wet = m_reverb.run(send);

        out[0] += wet[0];
        out[1] += wet[1];
    }

    return out;
}

std::size_t Mixer::active_voices() const {
    return static_cast<std::size_t>(
        std::count_if(m_voices.begin(), m_voices.end(), [](const Voice& v) { return v.active(); })
    );
}

}  // namespace openrac::audio
