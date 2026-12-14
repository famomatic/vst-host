#pragma once

#include "graph/Node.h"

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_dsp/juce_dsp.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstring>
#include <vector>

namespace host::graph::nodes
{
/// Learnable broadband noise reducer (spectral subtraction).
///
/// Workflow: enable Learning while only the noise (hiss / fan / white noise) is
/// present, then disable it. The average magnitude spectrum captured in between
/// becomes the noise profile, which is subtracted from the signal afterwards.
/// Until a profile exists the node passes audio through untouched.
///
/// STFT: 1024-point FFT, 75% overlap, sqrt-Hann analysis + synthesis windows.
/// Latency is fftSize - hop = 768 samples, reported via latencySamples().
class NoiseProfileNode : public Node
{
public:
    static constexpr int kFftOrder = 10;
    static constexpr int kFftSize = 1 << kFftOrder;
    static constexpr int kHop = kFftSize / 4;
    static constexpr int kLatency = kFftSize - kHop;
    static constexpr int kBins = kFftSize / 2 + 1;
    static constexpr int kMaxChannels = 8;

    NoiseProfileNode()
        : fft_(kFftOrder),
          window_(kFftSize),
          time_(kFftSize),
          freq_(kFftSize),
          gain_(kBins),
          gainTmp_(kBins),
          channels_(kMaxChannels)
    {
        for (int i = 0; i < kFftSize; ++i)
            window_[static_cast<size_t>(i)] = std::sqrt(0.5f * (1.0f - std::cos(juce::MathConstants<float>::twoPi * static_cast<float>(i) / static_cast<float>(kFftSize))));

        for (auto& c : channels_)
        {
            c.inFifo.assign(kFftSize, 0.0f);
            c.outAccum.assign(kFftSize, 0.0f);
            c.outFifo.assign(kHop, 0.0f);
            c.prevGain.assign(kBins, 1.0f);
            c.learnSum.assign(kBins, 0.0f);
            c.profile.assign(kBins, 0.0f);
        }
    }

    void prepare(double, int) override
    {
        // Reset streaming state only; the learned profile survives graph rebuilds.
        for (auto& c : channels_)
        {
            std::fill(c.inFifo.begin(), c.inFifo.end(), 0.0f);
            std::fill(c.outAccum.begin(), c.outAccum.end(), 0.0f);
            std::fill(c.outFifo.begin(), c.outFifo.end(), 0.0f);
            std::fill(c.prevGain.begin(), c.prevGain.end(), 1.0f);
        }
        rover_ = kLatency;
    }

    int latencySamples() const override { return kLatency; }

    void process(ProcessContext& ctx) override
    {
        const int frames = std::max(0, ctx.numFrames);
        const int inputs = std::max(0, ctx.numInputChannels);
        const int outputs = std::max(0, ctx.numOutputChannels);
        if (frames == 0 || outputs == 0 || ctx.outputChannels == nullptr)
            return;

        // Learning state transitions (audio thread only touches the profile).
        const bool learning = learning_.load(std::memory_order_relaxed);
        if (learning && ! wasLearning_)
        {
            for (auto& c : channels_)
                std::fill(c.learnSum.begin(), c.learnSum.end(), 0.0f);
            learnFrames_ = 0;
            hasProfile_.store(false, std::memory_order_relaxed);
        }
        else if (! learning && wasLearning_ && learnFrames_ > 0)
        {
            const float inv = 1.0f / static_cast<float>(learnFrames_);
            for (auto& c : channels_)
                for (size_t k = 0; k < c.profile.size(); ++k)
                    c.profile[k] = c.learnSum[k] * inv;
            hasProfile_.store(true, std::memory_order_relaxed);
        }
        wasLearning_ = learning;

        const float floorGain = juce::Decibels::decibelsToGain(-std::abs(reductionDb_.load(std::memory_order_relaxed)));
        const float oversub = sensitivity_.load(std::memory_order_relaxed);
        const bool active = hasProfile_.load(std::memory_order_relaxed) && ! learning;
        const int dspChannels = std::min(outputs, kMaxChannels);

        for (int ch = 0; ch < outputs; ++ch)
        {
            float* dest = ctx.outputChannels[ch];
            if (dest == nullptr)
                continue;
            const float* src = (inputs > 0 && ctx.inputChannels != nullptr) ? ctx.inputChannels[ch % inputs] : nullptr;
            if (src != nullptr && dest != src)
                juce::FloatVectorOperations::copy(dest, src, frames);
            else if (src == nullptr)
                juce::FloatVectorOperations::clear(dest, frames);
        }

        // The STFT always runs (unity gain until a profile exists) so the
        // reported latency stays truthful for delay compensation.
        const int roverStart = rover_;
        for (int ch = 0; ch < dspChannels; ++ch)
        {
            float* data = ctx.outputChannels[ch];
            if (data == nullptr)
                continue;
            auto& c = channels_[static_cast<size_t>(ch)];
            int rover = roverStart;

            for (int i = 0; i < frames; ++i)
            {
                c.inFifo[static_cast<size_t>(rover)] = data[i];
                data[i] = c.outFifo[static_cast<size_t>(rover - kLatency)];
                ++rover;

                if (rover >= kFftSize)
                {
                    rover = kLatency;
                    processFrame(c, learning, active, floorGain, oversub);
                }
            }
        }
        rover_ = (roverStart - kLatency + frames) % kHop + kLatency;
    }

    std::string name() const override { return "Noise Profile"; }
    std::string typeId() const override { return "NoiseProfile"; }

    std::vector<NodeParameter> getParameters() const override
    {
        return {
            { "reduction", "Reduction (dB)", reductionDb_.load(), 0.0, 60.0, 15.0, false, 0.5 },
            { "sensitivity", "Sensitivity", sensitivity_.load(), 0.5, 4.0, 1.5, false, 0.05 },
        };
    }

    void setParameters(const std::vector<NodeParameter>& parameters) override
    {
        for (const auto& p : parameters)
        {
            const auto v = static_cast<float>(p.value);
            if (p.id == "reduction") reductionDb_.store(v);
            else if (p.id == "sensitivity") sensitivity_.store(v);
        }
    }

    std::string saveExtraState() const override
    {
        if (! hasProfile())
            return {};
        // Layout: kMaxChannels * kBins little-endian floats.
        juce::MemoryBlock block(sizeof(float) * kMaxChannels * kBins);
        auto* dst = static_cast<float*>(block.getData());
        for (const auto& c : channels_)
        {
            std::memcpy(dst, c.profile.data(), sizeof(float) * kBins);
            dst += kBins;
        }
        return block.toBase64Encoding().toStdString();
    }

    void loadExtraState(const std::string& state) override
    {
        juce::MemoryBlock block;
        if (! block.fromBase64Encoding(juce::String(state)) || block.getSize() != sizeof(float) * kMaxChannels * kBins)
            return;
        const auto* src = static_cast<const float*>(block.getData());
        for (auto& c : channels_)
        {
            std::memcpy(c.profile.data(), src, sizeof(float) * kBins);
            src += kBins;
        }
        hasProfile_.store(true, std::memory_order_relaxed);
    }

    /// Learning mode: while on, the node averages the incoming spectrum into the
    /// noise profile (audio passes through unmodified). Turning it off applies it.
    void setLearning(bool shouldLearn) noexcept { learning_.store(shouldLearn, std::memory_order_relaxed); }
    [[nodiscard]] bool isLearning() const noexcept { return learning_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool hasProfile() const noexcept { return hasProfile_.load(std::memory_order_relaxed); }

private:
    struct Channel
    {
        std::vector<float> inFifo, outAccum, outFifo, prevGain, learnSum, profile;
    };

    void processFrame(Channel& c, bool learning, bool active, float floorGain, float oversub)
    {
        for (int k = 0; k < kFftSize; ++k)
            time_[static_cast<size_t>(k)] = { c.inFifo[static_cast<size_t>(k)] * window_[static_cast<size_t>(k)], 0.0f };

        fft_.perform(time_.data(), freq_.data(), false);

        if (learning)
        {
            for (int k = 0; k < kBins; ++k)
                c.learnSum[static_cast<size_t>(k)] += std::abs(freq_[static_cast<size_t>(k)]);
            // Count one frame per channel-0 pass: channels share timing, so use the first.
            if (&c == &channels_[0])
                ++learnFrames_;
        }
        else if (active)
        {
            for (int k = 0; k < kBins; ++k)
            {
                const float mag = std::abs(freq_[static_cast<size_t>(k)]);
                const float noise = c.profile[static_cast<size_t>(k)] * oversub;
                float g = mag > 1.0e-9f ? 1.0f - noise / mag : floorGain;
                gain_[static_cast<size_t>(k)] = std::max(floorGain, g);
            }
            // 3-tap smoothing across frequency, then fast-attack / slow-release across time.
            for (int k = 0; k < kBins; ++k)
            {
                const float a = gain_[static_cast<size_t>(std::max(0, k - 1))];
                const float b = gain_[static_cast<size_t>(k)];
                const float d = gain_[static_cast<size_t>(std::min(kBins - 1, k + 1))];
                gainTmp_[static_cast<size_t>(k)] = 0.25f * a + 0.5f * b + 0.25f * d;
            }
            for (int k = 0; k < kBins; ++k)
            {
                float& prev = c.prevGain[static_cast<size_t>(k)];
                const float target = gainTmp_[static_cast<size_t>(k)];
                prev = target > prev ? target : prev + (target - prev) * 0.35f;
                freq_[static_cast<size_t>(k)] *= prev;
                if (k > 0 && k < kFftSize / 2)
                    freq_[static_cast<size_t>(kFftSize - k)] *= prev;
            }
        }

        fft_.perform(freq_.data(), time_.data(), true);

        // sqrt-Hann at 75% overlap: window^2 sums to 2, so scale by 0.5.
        for (int k = 0; k < kFftSize; ++k)
            c.outAccum[static_cast<size_t>(k)] += time_[static_cast<size_t>(k)].real() * window_[static_cast<size_t>(k)] * 0.5f;

        std::memcpy(c.outFifo.data(), c.outAccum.data(), sizeof(float) * kHop);
        std::memmove(c.outAccum.data(), c.outAccum.data() + kHop, sizeof(float) * (kFftSize - kHop));
        std::fill(c.outAccum.begin() + (kFftSize - kHop), c.outAccum.end(), 0.0f);
        std::memmove(c.inFifo.data(), c.inFifo.data() + kHop, sizeof(float) * kLatency);
    }

    juce::dsp::FFT fft_;
    std::vector<float> window_;
    std::vector<std::complex<float>> time_, freq_;
    std::vector<float> gain_, gainTmp_;
    std::vector<Channel> channels_;

    std::atomic<float> reductionDb_ { 15.0f }, sensitivity_ { 1.5f };
    std::atomic<bool> learning_ { false }, hasProfile_ { false };
    bool wasLearning_ { false };
    int learnFrames_ { 0 };
    int rover_ { kLatency };
};
} // namespace host::graph::nodes
