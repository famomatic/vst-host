#pragma once

#include "graph/Node.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace host::graph::nodes
{
/// OBS-style noise gate. The gate opens when the (linked, peak) level exceeds
/// the open threshold and closes once it has stayed under the close threshold
/// for the hold time. Defaults match OBS: -26 / -32 dB, 25 ms attack,
/// 200 ms hold, 150 ms release.
class NoiseGateNode : public Node
{
public:
    void prepare(double sampleRate, int) override
    {
        sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
        gain_ = 0.0f;
        level_ = 0.0f;
        holdRemaining_ = 0;
        open_ = false;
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

        const float openLin = juce::Decibels::decibelsToGain(openDb_.load(std::memory_order_relaxed));
        const float closeLin = juce::Decibels::decibelsToGain(std::min(closeDb_.load(std::memory_order_relaxed),
                                                                       openDb_.load(std::memory_order_relaxed)));
        const float attackCoeff = timeToCoeff(attackMs_.load(std::memory_order_relaxed));
        const float releaseCoeff = timeToCoeff(releaseMs_.load(std::memory_order_relaxed));
        const int holdSamples = static_cast<int>(holdMs_.load(std::memory_order_relaxed) * 0.001 * sampleRate_);
        // Level follower: instant attack, ~5 ms release so brief zero crossings do not chatter the gate.
        const float levelRelease = timeToCoeff(5.0f);

        for (int i = 0; i < frames; ++i)
        {
            float peak = 0.0f;
            for (int ch = 0; ch < outputs; ++ch)
                if (ctx.outputChannels[ch] != nullptr)
                    peak = std::max(peak, std::abs(ctx.outputChannels[ch][i]));

            level_ = peak > level_ ? peak : level_ + (peak - level_) * levelRelease;
            currentLevel_.store(level_, std::memory_order_relaxed);

            if (level_ >= openLin)
            {
                open_ = true;
                holdRemaining_ = holdSamples;
            }
            else if (open_ && level_ < closeLin)
            {
                if (holdRemaining_ > 0)
                    --holdRemaining_;
                else
                    open_ = false;
            }
            else if (open_)
            {
                holdRemaining_ = holdSamples; // between thresholds: stay open and keep the hold armed
            }

            const float target = open_ ? 1.0f : 0.0f;
            gain_ += (target - gain_) * (open_ ? attackCoeff : releaseCoeff);

            for (int ch = 0; ch < outputs; ++ch)
                if (ctx.outputChannels[ch] != nullptr)
                    ctx.outputChannels[ch][i] *= gain_;
        }
    }

    std::string name() const override { return "Noise Gate"; }
    std::string typeId() const override { return "NoiseGate"; }

    std::vector<NodeParameter> getParameters() const override
    {
        return {
            { "openThreshold", "Open threshold (dB)", openDb_.load(), -96.0, 0.0, -26.0, false },
            { "closeThreshold", "Close threshold (dB)", closeDb_.load(), -96.0, 0.0, -32.0, false },
            { "attack", "Attack (ms)", attackMs_.load(), 1.0, 500.0, 25.0, false },
            { "hold", "Hold (ms)", holdMs_.load(), 0.0, 1000.0, 200.0, false },
            { "release", "Release (ms)", releaseMs_.load(), 1.0, 1000.0, 150.0, false },
        };
    }

    void setParameters(const std::vector<NodeParameter>& parameters) override
    {
        for (const auto& p : parameters)
        {
            const auto v = static_cast<float>(p.value);
            if (p.id == "openThreshold") openDb_.store(v);
            else if (p.id == "closeThreshold") closeDb_.store(v);
            else if (p.id == "attack") attackMs_.store(v);
            else if (p.id == "hold") holdMs_.store(v);
            else if (p.id == "release") releaseMs_.store(v);
        }
    }

    /// Last follower level (linear), for meters.
    float currentLevel() const noexcept { return currentLevel_.load(std::memory_order_relaxed); }

private:
    float timeToCoeff(float ms) const noexcept
    {
        const double samples = std::max(1.0, static_cast<double>(ms) * 0.001 * sampleRate_);
        return static_cast<float>(1.0 - std::exp(-1.0 / samples));
    }

    std::atomic<float> openDb_ { -26.0f }, closeDb_ { -32.0f };
    std::atomic<float> attackMs_ { 25.0f }, holdMs_ { 200.0f }, releaseMs_ { 150.0f };
    std::atomic<float> currentLevel_ { 0.0f };
    double sampleRate_ { 48000.0 };
    float gain_ { 0.0f }, level_ { 0.0f };
    int holdRemaining_ { 0 };
    bool open_ { false };
};
} // namespace host::graph::nodes
