#pragma once

#include <juce_core/juce_core.h>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace host::audio
{
    class DeviceEngine;

    /// Runs the host as an input *insert* inside Voicemeeter through its
    /// Remote API audio callback (VoicemeeterRemote64.dll, VBVMR_AUDIOCALLBACK_IN).
    ///
    /// Voicemeeter hands the audio of its input strips (two channels each) to the
    /// callback; every "lane" processes one strip with its own engine/graph and
    /// the result replaces that strip's audio before Voicemeeter mixes it. No
    /// virtual cable is involved, so the only added latency is the plug-in chain.
    ///
    /// The callback runs on Voicemeeter's time-critical thread: it must not block,
    /// so format changes (sample rate / frame size) are applied on the message
    /// thread and audio passes through untouched until that has finished.
    class VoicemeeterBridge
    {
    public:
        /// One processing lane: a Voicemeeter input strip and the engine (with its
        /// own graph) that processes it. Plug-ins are stateful, so two strips can
        /// never share a graph.
        struct Lane
        {
            int strip = 0;               // 0-based input strip (2 channels each)
            DeviceEngine* engine = nullptr;
        };

        VoicemeeterBridge();
        ~VoicemeeterBridge();

        VoicemeeterBridge(const VoicemeeterBridge&) = delete;
        VoicemeeterBridge& operator=(const VoicemeeterBridge&) = delete;

        /// Called on the message thread whenever Voicemeeter (re)starts its audio
        /// stream. The owner must reconfigure the engine for the given format and
        /// then call setReady().
        std::function<void(double sampleRate, int frameSize)> onFormat;

        /// Connects to Voicemeeter and starts the callback for the given lanes.
        /// Returns an empty string on success, otherwise a message describing what
        /// went wrong.
        juce::String start(const std::vector<Lane>& lanes);
        void stop();

        [[nodiscard]] bool isRunning() const noexcept { return running_.load(); }
        [[nodiscard]] double sampleRate() const noexcept { return formatRate_.load(); }
        [[nodiscard]] int frameSize() const noexcept { return formatFrame_.load(); }

        /// Diagnostics: processed buffers and the peak level of the selected strip
        /// before/after the graph (reset by calling takeStats()).
        struct Stats { unsigned processed = 0, passedThrough = 0; float peakIn = 0.0f, peakOut = 0.0f; };
        [[nodiscard]] Stats takeStats(size_t laneIndex = 0) noexcept;
        [[nodiscard]] size_t numLanes() const noexcept { return lanes_.size(); }

        /// Diagnostics (off by default): track the peak of every input channel
        /// Voicemeeter delivers, to find out which strips carry audio.
        void setChannelDiagnostics(bool on) noexcept { channelDiagnostics_.store(on); }
        [[nodiscard]] std::vector<float> takeChannelPeaks();

        /// The engine now matches the reported format: start processing audio.
        void setReady(double sampleRate, int frameSize) noexcept;

        /// True if the Voicemeeter Remote API DLL can be found.
        [[nodiscard]] static bool isInstalled();

    private:
        struct Api;
        static long callbackThunk(void* user, long command, void* data, long extra);
        long handleCallback(long command, void* data);
        void postFormat(double rate, int frame);

        struct LaneState
        {
            Lane lane;
            std::vector<float> scratch; // copy of the strip's input (2 x kMaxFrame)
            std::atomic<unsigned> processed { 0 }, passedThrough { 0 };
            std::atomic<float> peakIn { 0.0f }, peakOut { 0.0f };
        };

        std::unique_ptr<Api> api_;
        std::vector<std::unique_ptr<LaneState>> lanes_;
        std::atomic<bool> running_ { false };
        std::atomic<bool> ready_ { false };
        std::atomic<double> formatRate_ { 0.0 };
        std::atomic<int> formatFrame_ { 0 };
        std::atomic<double> readyRate_ { 0.0 };
        std::atomic<int> readyFrame_ { 0 };
        std::atomic<bool> channelDiagnostics_ { false };
        std::atomic<int> channelCount_ { 0 };
        std::atomic<float> channelPeaks_[128] {};

        // The graph writes its output into Voicemeeter's buffer, which may alias
        // the input buffer, so each lane keeps a scratch copy of its input.
        static constexpr int kMaxFrame = 16384;

        // Lets queued messages detect that the bridge no longer exists.
        std::shared_ptr<std::atomic<bool>> alive_ { std::make_shared<std::atomic<bool>>(true) };
    };
}
