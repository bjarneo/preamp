#include "dsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace dsp {

// Freeverb by Jezar at Dreampoint, in the public domain. It has eight damped
// combs and four allpasses per side, tuned at 44.1 kHz and scaled to the
// graph rate.
class Reverb {
public:
    Reverb() {
        // Room for the longest delay at 192 kHz, so a rate change never
        // allocates on the audio thread.
        const int most = int(std::ceil((1617 + Spread) * 192000.0 / 44100.0)) + 1;
        for (int i = 0; i < 8; ++i) {
            m_combL[i].buf.assign(most, 0.f);
            m_combR[i].buf.assign(most, 0.f);
        }
        for (int i = 0; i < 4; ++i) {
            m_apL[i].buf.assign(most, 0.f);
            m_apR[i].buf.assign(most, 0.f);
        }
        setRate(48000);
        setRoom(Room::Studio);
    }

    void setRate(double rate) {
        const double scale = std::clamp(rate, 8000.0, 192000.0) / 44100.0;
        static const int combs[8] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
        static const int passes[4] = {556, 441, 341, 225};
        for (int i = 0; i < 8; ++i) {
            m_combL[i].len = std::max(1, int(combs[i] * scale));
            m_combR[i].len = std::max(1, int((combs[i] + Spread) * scale));
        }
        for (int i = 0; i < 4; ++i) {
            m_apL[i].len = std::max(1, int(passes[i] * scale));
            m_apR[i].len = std::max(1, int((passes[i] + Spread) * scale));
        }
        clear();
    }

    void setRoom(Room room) {
        float size = .5f, damp = .5f;
        switch (room) {
        case Room::Small: size = .40f, damp = .60f, m_wet = .18f; break;
        case Room::Studio: size = .62f, damp = .45f, m_wet = .24f; break;
        case Room::Hall: size = .88f, damp = .25f, m_wet = .34f; break;
        case Room::Off: m_wet = 0; break;
        }
        m_feedback = size * .28f + .7f;
        m_damp1 = damp * .4f;
        m_damp2 = 1 - m_damp1;
    }

    void clear() {
        for (int i = 0; i < 8; ++i) {
            std::fill(m_combL[i].buf.begin(), m_combL[i].buf.end(), 0.f);
            std::fill(m_combR[i].buf.begin(), m_combR[i].buf.end(), 0.f);
            m_combL[i].idx = m_combR[i].idx = 0;
            m_combL[i].store = m_combR[i].store = 0;
        }
        for (int i = 0; i < 4; ++i) {
            std::fill(m_apL[i].buf.begin(), m_apL[i].buf.end(), 0.f);
            std::fill(m_apR[i].buf.begin(), m_apR[i].buf.end(), 0.f);
            m_apL[i].idx = m_apR[i].idx = 0;
        }
    }

    void process(float *left, float *right, uint32_t frames) {
        for (uint32_t n = 0; n < frames; ++n) {
            const float input = (left[n] + right[n]) * .015f;
            float outL = 0, outR = 0;
            for (int i = 0; i < 8; ++i) {
                outL += m_combL[i].process(input, m_feedback, m_damp1, m_damp2);
                outR += m_combR[i].process(input, m_feedback, m_damp1, m_damp2);
            }
            for (int i = 0; i < 4; ++i) {
                outL = m_apL[i].process(outL);
                outR = m_apR[i].process(outR);
            }
            left[n] += outL * m_wet;
            right[n] += outR * m_wet;
        }
    }

private:
    static constexpr int Spread = 23;

    struct Comb {
        std::vector<float> buf;
        int len = 1, idx = 0;
        float store = 0;
        float process(float in, float feedback, float damp1, float damp2) {
            const float out = buf[idx];
            store = out * damp2 + store * damp1;
            buf[idx] = in + store * feedback;
            if (++idx >= len)
                idx = 0;
            return out;
        }
    };
    struct Allpass {
        std::vector<float> buf;
        int len = 1, idx = 0;
        float process(float in) {
            const float held = buf[idx];
            buf[idx] = in + held * .5f;
            if (++idx >= len)
                idx = 0;
            return held - in;
        }
    };

    Comb m_combL[8], m_combR[8];
    Allpass m_apL[4], m_apR[4];
    float m_feedback = .84f, m_damp1 = .2f, m_damp2 = .8f, m_wet = 0;
};

namespace {

// ITU-R BS.1770-4 K-weighting biquads at any sample rate: high-shelf
// pre-filter followed by the RLB high-pass.
void designKWeighting(double sampleRate, eq::Coefficients &stage1, eq::Coefficients &stage2) {
    const double sr = std::clamp(sampleRate, 8000.0, 192000.0);
    {
        constexpr double f0 = 1681.974450955533;
        constexpr double gainDb = 3.999843853973347;
        constexpr double q = 0.7071752369554196;
        const double k = std::tan(M_PI * f0 / sr);
        const double vh = std::pow(10.0, gainDb / 20.0);
        const double vb = std::pow(vh, 0.4996667741545416);
        const double a0 = 1.0 + k / q + k * k;
        stage1.b0 = (vh + vb * k / q + k * k) / a0;
        stage1.b1 = 2.0 * (k * k - vh) / a0;
        stage1.b2 = (vh - vb * k / q + k * k) / a0;
        stage1.a1 = 2.0 * (k * k - 1.0) / a0;
        stage1.a2 = (1.0 - k / q + k * k) / a0;
    }
    {
        constexpr double f0 = 38.13547087602444;
        constexpr double q = 0.5003270373238773;
        const double k = std::tan(M_PI * f0 / sr);
        const double a0 = 1.0 + k / q + k * k;
        stage2.b0 = 1.0 / a0;
        stage2.b1 = -2.0 / a0;
        stage2.b2 = 1.0 / a0;
        stage2.a1 = 2.0 * (k * k - 1.0) / a0;
        stage2.a2 = (1.0 - k / q + k * k) / a0;
    }
}

inline double biquadStep(const eq::Coefficients &c, double (&z)[2], double in) {
    const double y = c.b0 * in + z[0];
    z[0] = c.b1 * in - c.a1 * y + z[1];
    z[1] = c.b2 * in - c.a2 * y;
    return y;
}

} // namespace

Params makeParams(double sampleRate, bool eqOn, const eq::Bands &left, const eq::Bands &right, double preampDb,
                  double width, Room room, double balance, bool bypassMatch, double bypassGainDb) {
    Params p;
    p.sampleRate = sampleRate;
    p.eq = eqOn;
    p.bypassMatch = bypassMatch;
    p.preamp = float(std::pow(10.0, preampDb / 20));
    p.bypassGain = float(std::pow(10.0, bypassGainDb / 20));
    const eq::Bands *sides[2] = {&left, &right};
    for (int ch = 0; ch < 2; ++ch)
        for (int i = 0; i < eq::BandCount && i < sides[ch]->size(); ++i)
            p.coeffs[ch][i] = eq::design((*sides[ch])[i], sampleRate);
    p.width = float(std::clamp(width, 0.0, 2.0));
    p.room = room;
    const double b = std::clamp(balance, -100.0, 100.0) / 100;
    p.balanceLeft = float(b > 0 ? 1 - b : 1);
    p.balanceRight = float(b < 0 ? 1 + b : 1);
    return p;
}

void Ring::write(const float *left, const float *right, uint32_t frames) {
    uint64_t w = m_write.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < frames; ++i)
        m_data[(w + i) & (Size - 1)] = (left[i] + right[i]) * .5f;
    m_write.store(w + frames, std::memory_order_release);
}

bool Ring::latest(float *dest, uint32_t count) const {
    const uint64_t w = m_write.load(std::memory_order_acquire);
    if (count > Size || w < count)
        return false;
    for (uint32_t i = 0; i < count; ++i)
        dest[i] = m_data[(w - count + i) & (Size - 1)];
    return true;
}

Processor::Processor() : m_reverb(std::make_unique<Reverb>()) {
    for (int ch = 0; ch < 2; ++ch) {
        m_a[ch].assign(plugins::MaxBlock, 0.f);
        m_b[ch].assign(plugins::MaxBlock, 0.f);
    }
}

Processor::~Processor() {
    for (auto *slot : {&m_params}) {
        delete slot->pending.exchange(nullptr);
        delete slot->retired.exchange(nullptr);
        delete slot->active;
    }
    delete m_chain.pending.exchange(nullptr);
    delete m_chain.retired.exchange(nullptr);
    delete m_chain.active;
}

template <typename T>
void Processor::postTo(Slot<T> &slot, T *next) {
    // Whatever was still pending never reached the audio thread.
    delete slot.pending.exchange(next, std::memory_order_acq_rel);
}

template <typename T>
void Processor::adopt(Slot<T> &slot) {
    // Take the new one only when the last one handed back has been freed, so
    // there is never more than one waiting for the main thread.
    if (slot.retired.load(std::memory_order_acquire))
        return;
    T *next = slot.pending.exchange(nullptr, std::memory_order_acq_rel);
    if (!next)
        return;
    slot.retired.store(slot.active, std::memory_order_release);
    slot.active = next;
}

template <typename T>
void Processor::collectFrom(Slot<T> &slot) {
    delete slot.retired.exchange(nullptr, std::memory_order_acq_rel);
}

void Processor::post(const Params &params) { postTo(m_params, new Params(params)); }
void Processor::post(std::unique_ptr<Chain> chain) { postTo(m_chain, chain.release()); }

void Processor::collect() {
    collectFrom(m_params);
    collectFrom(m_chain);
}

void Processor::process(const float *const in[2], float *const out[2], uint32_t frames) {
#if defined(__SSE__)
    // Reverb tails and biquads decay into denormals, which are slow on x86.
    _mm_setcsr(_mm_getcsr() | 0x8040);
#endif
    adopt(m_params);
    adopt(m_chain);
    uint32_t done = 0;
    while (done < frames) {
        const uint32_t n = std::min(frames - done, plugins::MaxBlock);
        const float *src[2] = {in[0] + done, in[1] + done};
        float *dst[2] = {out[0] + done, out[1] + done};
        block(src, dst, n);
        done += n;
    }
}

void Processor::block(const float *const in[2], float *const out[2], uint32_t frames) {
    const Params *p = m_params.active;
    if (!p) {
        for (int ch = 0; ch < 2; ++ch)
            std::memcpy(out[ch], in[ch], frames * sizeof(float));
        m_ring.write(out[0], out[1], frames);
        return;
    }
    const bool firstBlock = m_rate == 0;
    if (p->sampleRate != m_rate) {
        m_rate = p->sampleRate;
        m_reverb->setRate(m_rate);
        designKWeighting(m_rate, m_kStage1, m_kStage2);
        std::memset(m_z, 0, sizeof(m_z));
        std::memset(m_kIn, 0, sizeof(m_kIn));
        std::memset(m_kEq, 0, sizeof(m_kEq));
        m_powIn = m_powEq = m_activeSec = 0;
    }

    float *a[2] = {m_a[0].data(), m_a[1].data()};
    float *b[2] = {m_b[0].data(), m_b[1].data()};
    const float step = 1.f / float(frames);

    auto runBiquads = [&](float *buf[2]) {
        for (int ch = 0; ch < 2; ++ch) {
            for (int k = 0; k < eq::BandCount; ++k) {
                const eq::Coefficients &c = p->coeffs[ch][k];
                double z1 = m_z[ch][k][0], z2 = m_z[ch][k][1];
                if (c.b0 == 1 && c.b1 == 0 && c.b2 == 0 && c.a1 == 0 && c.a2 == 0 && z1 == 0 && z2 == 0)
                    continue;
                float *x = buf[ch];
                for (uint32_t i = 0; i < frames; ++i) {
                    const double in0 = x[i];
                    const double y = c.b0 * in0 + z1;
                    z1 = c.b1 * in0 - c.a1 * y + z2;
                    z2 = c.b2 * in0 - c.a2 * y;
                    x[i] = float(y);
                }
                m_z[ch][k][0] = z1;
                m_z[ch][k][1] = z2;
            }
        }
    };

    if (p->bypassMatch) {
        const bool curveChanged = !m_hasCurve || p->preamp != m_lastPreamp ||
                                  std::memcmp(p->coeffs, m_lastCoeffs, sizeof(m_lastCoeffs)) != 0;
        if (!m_wasBypassMatch || curveChanged) {
            m_lastPreamp = p->preamp;
            std::memcpy(m_lastCoeffs, p->coeffs, sizeof(m_lastCoeffs));
            m_hasCurve = true;
            m_powIn = m_powEq = m_activeSec = 0;
            if (!m_wasBypassMatch) {
                std::memset(m_kIn, 0, sizeof(m_kIn));
                std::memset(m_kEq, 0, sizeof(m_kEq));
                if (firstBlock) {
                    m_preamp = p->preamp;
                    m_eqMix = p->eq ? 1.f : 0.f;
                    m_matchGain = p->bypassGain;
                } else {
                    m_eqMix = m_wasEq ? 1.f : 0.f;
                    // Start from the current bypass level so enabling match while
                    // bypassed ramps smoothly instead of stepping.
                    m_matchGain = m_wasEq ? p->bypassGain : m_preamp;
                    if (!m_wasEq)
                        m_preamp = p->preamp;
                }
            }
        }

        // Always keep the EQ path warm in b[] so toggling bypass is click-free
        // and live K-weighted loudness can be measured continuously.
        for (int ch = 0; ch < 2; ++ch)
            for (uint32_t i = 0; i < frames; ++i)
                b[ch][i] = in[ch][i] * (m_preamp + (p->preamp - m_preamp) * float(i + 1) * step);
        m_preamp = p->preamp;
        runBiquads(b);

        double sumIn = 0, sumEq = 0;
        for (uint32_t i = 0; i < frames; ++i) {
            for (int ch = 0; ch < 2; ++ch) {
                const double kIn = biquadStep(m_kStage2, m_kIn[ch][1], biquadStep(m_kStage1, m_kIn[ch][0], in[ch][i]));
                const double kEq = biquadStep(m_kStage2, m_kEq[ch][1], biquadStep(m_kStage1, m_kEq[ch][0], b[ch][i]));
                sumIn += kIn * kIn;
                sumEq += kEq * kEq;
            }
        }
        const double blockIn = sumIn / (2.0 * frames);
        const double blockEq = sumEq / (2.0 * frames);
        const double dt = double(frames) / std::max(8000.0, m_rate);
        constexpr double GatePower = 3.16227766e-6; // -55 dBFS
        constexpr double MeterTau = 1.5;            // seconds
        if (blockIn > GatePower) {
            const double alpha = m_activeSec < MeterTau ? dt / (m_activeSec + dt) : 1.0 - std::exp(-dt / MeterTau);
            m_powIn += alpha * (blockIn - m_powIn);
            m_powEq += alpha * (blockEq - m_powEq);
            m_activeSec += dt;
        }

        float matchTarget = p->bypassGain;
        if (m_powIn > GatePower && m_activeSec > 0) {
            const float measured = std::clamp(float(std::sqrt(std::max(0.0, m_powEq / m_powIn))), 0.f, 1.f);
            const float confidence = std::min(1.f, float(m_activeSec / 0.4));
            matchTarget = p->bypassGain + (measured - p->bypassGain) * confidence;
        }
        const float gainAlpha = float(1.0 - std::exp(-dt / 0.1));
        const float nextMatch = m_matchGain + (matchTarget - m_matchGain) * gainAlpha;
        const float mixTarget = p->eq ? 1.f : 0.f;

        for (int ch = 0; ch < 2; ++ch) {
            for (uint32_t i = 0; i < frames; ++i) {
                const float t = float(i + 1) * step;
                const float mix = m_eqMix + (mixTarget - m_eqMix) * t;
                const float mg = m_matchGain + (nextMatch - m_matchGain) * t;
                a[ch][i] = b[ch][i] * mix + in[ch][i] * mg * (1.f - mix);
            }
        }
        m_eqMix = mixTarget;
        m_matchGain = nextMatch;
    } else {
        if (m_wasBypassMatch && !m_wasEq)
            m_preamp = m_matchGain;
        // Preamp, ramped across the block.
        const float preampTarget = p->eq ? p->preamp : 1.f;
        for (int ch = 0; ch < 2; ++ch)
            for (uint32_t i = 0; i < frames; ++i)
                a[ch][i] = in[ch][i] * (m_preamp + (preampTarget - m_preamp) * float(i + 1) * step);
        m_preamp = preampTarget;

        if (p->eq) {
            runBiquads(a);
        } else if (m_wasEq || m_wasBypassMatch) {
            std::memset(m_z, 0, sizeof(m_z));
        }
    }
    m_wasEq = p->eq;
    m_wasBypassMatch = p->bypassMatch;

    if (Chain *chain = m_chain.active) {
        for (auto &instance : chain->instances) {
            instance->run(a, b, frames);
            std::swap(a[0], b[0]);
            std::swap(a[1], b[1]);
        }
    }

    // Width as mid and side. A width of 1 leaves the signal alone.
    if (p->width != 1.f || m_width != 1.f) {
        for (uint32_t i = 0; i < frames; ++i) {
            const float w = m_width + (p->width - m_width) * float(i + 1) * step;
            const float mid = (a[0][i] + a[1][i]) * .5f;
            const float side = (a[0][i] - a[1][i]) * .5f * w;
            a[0][i] = mid + side;
            a[1][i] = mid - side;
        }
        m_width = p->width;
    }

    static thread_local Room room = Room::Off;
    if (p->room != room) {
        if (room == Room::Off)
            m_reverb->clear();
        room = p->room;
        m_reverb->setRoom(room);
    }
    if (room != Room::Off)
        m_reverb->process(a[0], a[1], frames);

    const float targets[2] = {p->balanceLeft, p->balanceRight};
    for (int ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < frames; ++i)
            out[ch][i] = a[ch][i] * (m_balance[ch] + (targets[ch] - m_balance[ch]) * float(i + 1) * step);
        m_balance[ch] = targets[ch];
    }
    m_ring.write(out[0], out[1], frames);
}

} // namespace dsp
