#pragma once

#include <juce_core/juce_core.h>
#include <vector>

namespace host::persist
{
    struct EngineSettings
    {
        double sampleRate { 48000.0 };
        int blockSize { 256 };
        // Resampler quality used by the device engine when bridging between
        // the hardware sample rate and the engine sample rate. Persisted so
        // the user's CPU/quality trade-off survives restarts.
        int resamplerQuality { 2 }; // 0=Linear 1=CatmullRom 2=Lagrange 3=WindowedSinc
        // Plugin Delay Compensation master switch. When enabled the graph
        // runtime inserts delay lines so parallel paths stay sample-aligned
        // with the longest-latency chain.
        bool pdcEnabled { true };
        // Hosted-plug-in latency options (see host::plugin::gPluginAsyncBlocks).
        // 0 = lowest latency: plug-ins run on the audio thread at the host rate.
        int pluginAsyncBlocks { 0 };
        // 0 = run plug-ins at the host rate; e.g. 48000 caps them and resamples.
        double pluginMaxSampleRate { 0.0 };
        // Voicemeeter callback mode: the host runs as an input insert inside
        // Voicemeeter instead of opening an audio device (no virtual cable).
        bool voicemeeterEnabled { false };
        int voicemeeterStrip { 0 }; // 0-based hardware input strip that gets processed (the "primary" one)
        // Bit i set = hardware strip i is processed too, by its own graph (plug-ins
        // are stateful, so every strip needs its own instances).
        int voicemeeterExtraStrips { 0 };
        // Frames of buffering between Voicemeeter's audio thread and the plug-in
        // chain. 0 = process inside Voicemeeter's thread (a chain slower than one
        // frame makes Voicemeeter itself stutter); N = process on a worker thread
        // N frames behind.
        int voicemeeterBufferFrames { 3 };
        // Main editor view: false = node graph (advanced routing), true = list (simple serial chain).
        bool listView { false };
    };

    class Config
    {
    public:
        Config() = default;

        void setEngineSettings(const EngineSettings& settings) { engineSettings = settings; }
        EngineSettings getEngineSettings() const noexcept { return engineSettings; }

        void setPluginDirectories(const std::vector<juce::File>& dirs);
        const std::vector<juce::File>& getPluginDirectories() const noexcept { return pluginDirectories; }

        void setDefaultPreset(const juce::File& presetFile) { defaultPreset = presetFile; }
        juce::File getDefaultPreset() const noexcept { return defaultPreset; }
        void clearDefaultPreset() { defaultPreset = juce::File(); }

        void setLanguage(const juce::String& languageCode) { language = languageCode; }
        juce::String getLanguage() const noexcept { return language; }

        // The AudioDeviceManager state as an XML string. Persisting this lets
        // the chosen driver / input / output device, sample rate, buffer size
        // and active channel mask survive a restart, which the engine settings
        // alone do not capture. Empty when never saved.
        void setAudioDeviceState(const juce::String& state) { audioDeviceState = state; }
        juce::String getAudioDeviceState() const noexcept { return audioDeviceState; }

        bool load(const juce::File& file);
        bool save(const juce::File& file) const;

    private:
        EngineSettings engineSettings;
        std::vector<juce::File> pluginDirectories;
        juce::File defaultPreset;
        juce::String language { "en" };
        juce::String audioDeviceState;
    };
}
