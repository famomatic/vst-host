#pragma once

#include "graph/Node.h"
#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <vector>

namespace host::graph::nodes
{
    class AudioInNode : public Node
    {
    public:
        AudioInNode()
        {
            // Diagnostic override: VSTHOST_INPUT_MODE=0..4 forces the input mode
            // regardless of what the project stores.
            const auto env = juce::SystemStats::getEnvironmentVariable("VSTHOST_INPUT_MODE", {});
            if (env.isNotEmpty())
            {
                mode_.store(juce::jlimit(0, 4, env.getIntValue()));
                forcedMode_ = true; // effective mode only; savedMode_ keeps the user's setting
            }
        }

        // How the captured device channels are presented to the graph.
        enum Mode
        {
            autoPolarity = 0, // stereo, right channel polarity auto-corrected when it is anti-phase to left
            stereoRaw = 1,    // device channels untouched
            leftToBoth = 2,   // left channel duplicated to every output
            rightToBoth = 3,  // right channel duplicated to every output
            monoSum = 4       // (L+R)/2 on every output
        };

        void prepare(double sampleRate, int) override
        {
            sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
            sumLL_ = sumRR_ = sumLR_ = 0.0;
            invertRight_ = false;
            rightGain_ = 1.0f;

            // Sync-offset delay lines (up to kMaxOffsetMs), allocated here so
            // process() never allocates.
            delaySize_ = static_cast<int>(sampleRate_ * kMaxOffsetMs * 0.001) + 1;
            for (auto& line : delayLine_)
                line.assign(static_cast<size_t>(delaySize_), 0.0f);
            delayWrite_ = 0;
            outputGain_ = (isOpen() ? 1.0f : 0.0f);
        }

        void process(ProcessContext& context) override
        {
            processCapture(context);

            const int frames = std::max(0, context.numFrames);
            const int outputs = std::max(0, context.numOutputChannels);
            if (frames == 0 || outputs == 0 || context.outputChannels == nullptr)
                return;

            // Sync offset: delay the captured audio by N ms.
            const int offsetSamples = juce::jlimit(0, delaySize_ - 1,
                static_cast<int>(syncOffsetMs_.load(std::memory_order_relaxed) * 0.001 * sampleRate_));
            if (offsetSamples > 0 && delaySize_ > 1)
            {
                const int lines = std::min(outputs, static_cast<int>(delayLine_.size()));
                for (int ch = 0; ch < lines; ++ch)
                {
                    float* data = context.outputChannels[ch];
                    auto& line = delayLine_[static_cast<size_t>(ch)];
                    if (data == nullptr || line.empty())
                        continue;
                    int w = delayWrite_;
                    for (int i = 0; i < frames; ++i)
                    {
                        int r = w - offsetSamples;
                        if (r < 0) r += delaySize_;
                        const float delayed = line[static_cast<size_t>(r)];
                        line[static_cast<size_t>(w)] = data[i];
                        data[i] = delayed;
                        if (++w >= delaySize_) w = 0;
                    }
                }
                delayWrite_ = (delayWrite_ + frames) % delaySize_;
            }
            else if (delaySize_ > 1)
            {
                // Keep the lines current so raising the offset later starts from real audio.
                const int lines = std::min(outputs, static_cast<int>(delayLine_.size()));
                for (int ch = 0; ch < lines; ++ch)
                {
                    const float* data = context.outputChannels[ch];
                    auto& line = delayLine_[static_cast<size_t>(ch)];
                    if (data == nullptr || line.empty())
                        continue;
                    int w = delayWrite_;
                    for (int i = 0; i < frames; ++i)
                    {
                        line[static_cast<size_t>(w)] = data[i];
                        if (++w >= delaySize_) w = 0;
                    }
                }
                delayWrite_ = (delayWrite_ + frames) % delaySize_;
            }

            // Mute / push-to-talk with a short ramp so switching never clicks.
            const float target = isOpen() ? 1.0f : 0.0f;
            if (outputGain_ != target || target == 0.0f)
            {
                const float start = outputGain_;
                const float step = (target - start) / static_cast<float>(frames);
                for (int ch = 0; ch < outputs; ++ch)
                {
                    float* data = context.outputChannels[ch];
                    if (data == nullptr)
                        continue;
                    float g = start;
                    for (int i = 0; i < frames; ++i)
                    {
                        g += step;
                        data[i] *= g;
                    }
                }
                outputGain_ = target;
            }
        }

        // Mute and push-to-talk. Called from the hotkey service (message thread).
        void setMuted(bool muted) noexcept { muted_.store(muted); }
        bool isMuted() const noexcept { return muted_.load(); }
        void setPushToTalkEnabled(bool enabled) noexcept { pttEnabled_.store(enabled); }
        void setPushToTalkHeld(bool held) noexcept { pttHeld_.store(held); }
        bool isOpen() const noexcept
        {
            return ! muted_.load(std::memory_order_relaxed)
                   && (! pttEnabled_.load(std::memory_order_relaxed) || pttHeld_.load(std::memory_order_relaxed));
        }

    private:
        void processCapture(ProcessContext& context)
        {
            // Forward the host input captured by the engine into the node's
            // output buffer so downstream nodes receive it.
            const int frames = std::max(0, context.numFrames);
            const int inputs = std::max(0, context.numInputChannels);
            const int outputs = std::max(0, context.numOutputChannels);
            if (frames == 0 || outputs == 0 || context.outputChannels == nullptr)
                return;

            const float* left = (inputs > 0 && context.inputChannels != nullptr) ? context.inputChannels[0] : nullptr;
            const float* right = (inputs > 1 && context.inputChannels != nullptr) ? context.inputChannels[1] : nullptr;
            const int mode = mode_.load(std::memory_order_relaxed);

            if (left != nullptr && right != nullptr && outputs >= 2 && mode != stereoRaw)
            {
                processStereo(context, left, right, frames, outputs, mode);
                return;
            }

            for (int outCh = 0; outCh < outputs; ++outCh)
            {
                float* dest = context.outputChannels[outCh];
                if (dest == nullptr)
                    continue;

                if (inputs > 0 && context.inputChannels != nullptr)
                {
                    const int srcCh = outCh % inputs;
                    const float* src = context.inputChannels[srcCh];
                    if (src != nullptr)
                    {
                        juce::FloatVectorOperations::copy(dest, src, frames);
                        continue;
                    }
                }
                juce::FloatVectorOperations::clear(dest, frames);
            }
        }

    public:
        std::string name() const override { return "Audio In"; }

        std::vector<NodeParameter> getParameters() const override
        {
            // 0=Auto polarity 1=Stereo raw 2=Left->both 3=Right->both 4=Mono sum
            return {
                { "mode", "Input mode: 0 auto-stereo, 1 raw, 2 L->both (mono!), 3 R->both (mono!), 4 mono sum", static_cast<double>(savedMode_.load()), 0.0, 4.0, 0.0, false, 1.0 },
                { "mute", "Mute (0/1)", muted_.load() ? 1.0 : 0.0, 0.0, 1.0, 0.0, false, 1.0 },
                { "pushToTalk", "Push-to-talk (0/1)", pttEnabled_.load() ? 1.0 : 0.0, 0.0, 1.0, 0.0, false, 1.0 },
                { "syncOffset", "Sync offset (ms)", static_cast<double>(syncOffsetMs_.load()), 0.0, kMaxOffsetMs, 0.0, false, 1.0 },
            };
        }

        void setParameters(const std::vector<NodeParameter>& parameters) override
        {
            for (const auto& p : parameters)
            {
                if (p.id == "mode")
                {
                    const int m = juce::jlimit(0, 4, static_cast<int>(std::lround(p.value)));
                    savedMode_.store(m);
                    if (! forcedMode_)
                        mode_.store(m);
                }
                else if (p.id == "mute")
                    muted_.store(p.value >= 0.5);
                else if (p.id == "pushToTalk")
                    pttEnabled_.store(p.value >= 0.5);
                else if (p.id == "syncOffset")
                    syncOffsetMs_.store(static_cast<float>(juce::jlimit(0.0, kMaxOffsetMs, p.value)));
            }
        }

    private:
        void processStereo(ProcessContext& context, const float* left, const float* right,
                           int frames, int outputs, int mode)
        {
            float* outL = context.outputChannels[0];
            float* outR = context.outputChannels[1];
            if (outL == nullptr || outR == nullptr)
                return;

            if (mode == autoPolarity)
            {
                // Some stereo mic arrays deliver the two capsules in anti-phase.
                // A later L+R downmix (many voice plug-ins do this internally)
                // then cancels the signal and sounds metallic/robotic. Track
                // the L/R correlation over ~1 s and flip the right channel's
                // polarity while it is strongly negative.
                double ll = 0.0, rr = 0.0, lr = 0.0;
                for (int i = 0; i < frames; ++i)
                {
                    const double l = left[i], r = right[i];
                    ll += l * l; rr += r * r; lr += l * r;
                }
                const double decay = std::exp(-static_cast<double>(frames) / sampleRate_);
                sumLL_ = sumLL_ * decay + ll;
                sumRR_ = sumRR_ * decay + rr;
                sumLR_ = sumLR_ * decay + lr;

                // Only decide while there is real signal (about -50 dBFS RMS or louder).
                const double window = sampleRate_;
                if (sumLL_ / window > 1.0e-5 && sumRR_ / window > 1.0e-5)
                {
                    const double corr = sumLR_ / std::sqrt(sumLL_ * sumRR_);
                    if (! invertRight_ && corr < -0.4)
                        invertRight_ = true;
                    else if (invertRight_ && corr > 0.1)
                        invertRight_ = false;
                }

                const float targetGain = invertRight_ ? -1.0f : 1.0f;
                const float startGain = rightGain_;
                const float step = (targetGain - startGain) / static_cast<float>(frames);
                float g = startGain;
                for (int i = 0; i < frames; ++i)
                {
                    g += step;
                    outL[i] = left[i];
                    outR[i] = right[i] * g;
                }
                rightGain_ = targetGain;
            }
            else if (mode == leftToBoth)
            {
                juce::FloatVectorOperations::copy(outL, left, frames);
                juce::FloatVectorOperations::copy(outR, left, frames);
            }
            else if (mode == rightToBoth)
            {
                juce::FloatVectorOperations::copy(outL, right, frames);
                juce::FloatVectorOperations::copy(outR, right, frames);
            }
            else // monoSum
            {
                for (int i = 0; i < frames; ++i)
                {
                    const float m = 0.5f * (left[i] + right[i]);
                    outL[i] = m;
                    outR[i] = m;
                }
            }

            for (int ch = 2; ch < outputs; ++ch)
                if (float* dest = context.outputChannels[ch])
                    juce::FloatVectorOperations::clear(dest, frames);
        }

        std::atomic<int> mode_ { autoPolarity };      // mode used by process()
        std::atomic<int> savedMode_ { autoPolarity }; // mode stored in projects
        bool forcedMode_ { false };
        static constexpr double kMaxOffsetMs = 1000.0;
        std::atomic<bool> muted_ { false }, pttEnabled_ { false }, pttHeld_ { false };
        std::atomic<float> syncOffsetMs_ { 0.0f };
        std::array<std::vector<float>, 2> delayLine_;
        int delaySize_ { 0 }, delayWrite_ { 0 };
        float outputGain_ { 1.0f };
        double sampleRate_ { 48000.0 };
        double sumLL_ { 0.0 }, sumRR_ { 0.0 }, sumLR_ { 0.0 };
        bool invertRight_ { false };
        float rightGain_ { 1.0f };
    };
}
