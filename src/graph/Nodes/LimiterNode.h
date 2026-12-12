#pragma once

#include "graph/Node.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace host::graph::nodes
{
/// OBS-style limiter: linked-channel peak limiter with instant attack and a
/// smoothed release. Defaults match OBS: -6 dB threshold, 60 ms release.
class LimiterNode : public Node
{
public:
    void prepare(double sampleRate, int) override
    {
        sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
        gain_ = 1.0f;
    }

    void process(ProcessContext& ctx) override
    {
        const int frames = std::max(0, ctx.numFrames);
        const int inputs = std::max(0, ctx.numInputChannels);
        const int outputs = std::max(0, ctx.numOutputChannels);
        if (frames == 0 || outputs == 0 || ctx.outputChannels == nullptr)
            return;

        for (int ch = 0; ch < outputs; ++ch)
        {
            float* dest = ctx.outputChannels[ch];
            if (dest == nullptr)
                continue;
            const float* src = (inputs > 0 && ctx.inputChannels != nullptr) ? ctx.inputChannels[ch % inputs] : nullptr;
            if (src != nullptr)
                juce::FloatVectorOperations::copy(dest, src, frames);
            else
                juce::FloatVectorOperations::clear(dest, frames);
        }

        const float threshold = juce::Decibels::decibelsToGain(thresholdDb_.load(std::memory_order_relaxed));
        const double releaseSamples = std::max(1.0, releaseMs_.load(std::memory_order_relaxed) * 0.001 * sampleRate_);
        const float releaseCoeff = static_cast<float>(1.0 - std::exp(-1.0 / releaseSamples));

        for (int i = 0; i < frames; ++i)
        {
            float peak = 0.0f;
            for (int ch = 0; ch < outputs; ++ch)
                if (ctx.outputChannels[ch] != nullptr)
                    peak = std::max(peak, std::abs(ctx.outputChannels[ch][i]));

            const float needed = peak > threshold ? threshold / peak : 1.0f;
            if (needed < gain_)
                gain_ = needed;                                  // instant attack: never exceed the threshold
            else
                gain_ += (1.0f - gain_) * releaseCoeff;          // smoothed release

            for (int ch = 0; ch < outputs; ++ch)
                if (ctx.outputChannels[ch] != nullptr)
                    ctx.outputChannels[ch][i] *= gain_;
        }
        reductionDb_.store(juce::Decibels::gainToDecibels(gain_), std::memory_order_relaxed);
    }

    std::string name() const override { return "Limiter"; }
    std::string typeId() const override { return "Limiter"; }

    std::vector<NodeParameter> getParameters() const override
    {
        return {
            { "threshold", "Threshold (dB)", thresholdDb_.load(), -60.0, 0.0, -6.0, false },
            { "release", "Release (ms)", releaseMs_.load(), 1.0, 1000.0, 60.0, false },
        };
    }

    void setParameters(const std::vector<NodeParameter>& parameters) override
    {
        for (const auto& p : parameters)
        {
            const auto v = static_cast<float>(p.value);
            if (p.id == "threshold") thresholdDb_.store(v);
            else if (p.id == "release") releaseMs_.store(v);
        }
    }

    /// Current gain reduction in dB (<= 0), for meters.
    float gainReductionDb() const noexcept { return reductionDb_.load(std::memory_order_relaxed); }

private:
    std::atomic<float> thresholdDb_ { -6.0f }, releaseMs_ { 60.0f }, reductionDb_ { 0.0f };
    double sampleRate_ { 48000.0 };
    float gain_ { 1.0f };
};
} // namespace host::graph::nodes
