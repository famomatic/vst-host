#include "audio/DeviceEngine.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace host::audio
{
    struct DeviceEngine::ProcessingState
    {
        juce::AudioBuffer<float> engineBuffer;
        BlockResampler inputResampler;
        BlockResampler outputResampler;
        std::vector<const float*> inputPointerScratch;
        std::vector<float*> outputPointerScratch;
        std::vector<float*> engineWritePointers;
        std::vector<const float*> engineReadPointers;
        int engineBlockSize { 1 };
        // Device and engine run at the same rate and block size: audio can go
        // straight through the graph without the resampler FIFOs, which would
        // otherwise hold back about one block on the input and one on the output.
        bool directPath { false };
    };

    namespace
    {
        constexpr int resamplerMargin = 12;

        [[nodiscard]] double safeRatio(double numerator, double denominator) noexcept
        {
            if (denominator <= 0.0 || numerator <= 0.0)
                return 1.0;
            return numerator / denominator;
        }
    }

    DeviceEngine::DeviceEngine()
    {
        deviceInfo.sampleRate = engineConfig.sampleRate;
        deviceInfo.blockSize = engineConfig.blockSize;
        deviceInfo.inputChannels = 2;
        deviceInfo.outputChannels = 2;
        rebuildProcessingState(engineConfig, deviceInfo);
    }

    DeviceEngine::~DeviceEngine() { stopRecording(); }

    void DeviceEngine::startRecording(double sampleRate)
    {
        stopRecording();
        if (juce::SystemStats::getEnvironmentVariable("VSTHOST_RECORD", "0") != "1")
            return;

        const auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("VSTHost");
        dir.createDirectory();
        const auto stamp = juce::Time::getCurrentTime().formatted("%Y%m%d_%H%M%S");
        recThread_ = std::make_unique<juce::TimeSliceThread>("VSTHostRecorder");
        recThread_->startThread();

        juce::WavAudioFormat wav;
        const auto make = [&](const juce::String& name) -> std::unique_ptr<juce::AudioFormatWriter::ThreadedWriter>
        {
            const auto file = dir.getChildFile(name + "_" + stamp + ".wav");
            std::unique_ptr<juce::FileOutputStream> os(file.createOutputStream());
            if (os == nullptr)
                return {};
            std::unique_ptr<juce::AudioFormatWriter> w(wav.createWriterFor(os.get(), sampleRate, 2, 24, {}, 0));
            if (w == nullptr)
                return {};
            os.release();
            juce::Logger::writeToLog("[DeviceEngine] recording " + file.getFullPathName());
            return std::make_unique<juce::AudioFormatWriter::ThreadedWriter>(w.release(), *recThread_, 1 << 18);
        };
        recIn_ = make("rec_input");
        recOut_ = make("rec_output");
        recInPtr_.store(recIn_.get());
        recOutPtr_.store(recOut_.get());
    }

    void DeviceEngine::stopRecording()
    {
        recInPtr_.store(nullptr);
        recOutPtr_.store(nullptr);
        recIn_.reset();
        recOut_.reset();
        recThread_.reset();
    }

    void DeviceEngine::setGraph(std::shared_ptr<host::graph::GraphEngine> newGraph)
    {
        graphEngine.store(std::move(newGraph));

        EngineConfig cfg = getEngineConfig();

        if (auto graph = graphEngine.load())
        {
            graph->setPdcEnabled(cfg.pdcEnabled);
            graph->setEngineFormat(cfg.sampleRate, cfg.blockSize);
            graph->prepare();
        }
    }

    EngineConfig DeviceEngine::getEngineConfig() const
    {
        const std::lock_guard<std::mutex> lock(configMutex_);
        return engineConfig;
    }

    void DeviceEngine::setEngineConfig(const EngineConfig& cfg)
    {
        DeviceInfo currentDeviceInfo;
        EngineConfig appliedConfig = cfg;

        {
            const std::lock_guard<std::mutex> lock(configMutex_);
            engineConfig = cfg;
            currentDeviceInfo = deviceInfo;
            appliedConfig = engineConfig;
        }

        rebuildProcessingState(appliedConfig, currentDeviceInfo);

        if (auto graph = graphEngine.load())
        {
            graph->setPdcEnabled(appliedConfig.pdcEnabled);
            graph->setEngineFormat(appliedConfig.sampleRate, appliedConfig.blockSize);
            // Do NOT call graph->prepare() here. setEngineConfig can be invoked
            // from the preferences change callback while a background session
            // restore is rebuilding the graph on another thread; calling
            // prepare() concurrently with that rebuild caused an access
            // violation when opening Preferences. The graph is (re)prepared
            // on audioDeviceAboutToStart and whenever the graph topology
            // changes, which covers the legitimate cases.
        }
    }

    void DeviceEngine::setDeviceInfo(const DeviceInfo& info)
    {
        EngineConfig currentEngineConfig;
        DeviceInfo appliedInfo = info;

        {
            const std::lock_guard<std::mutex> lock(configMutex_);
            deviceInfo = info;
            currentEngineConfig = engineConfig;
            appliedInfo = deviceInfo;
        }

        rebuildProcessingState(currentEngineConfig, appliedInfo);
    }

    DeviceInfo DeviceEngine::getDeviceInfo() const
    {
        const std::lock_guard<std::mutex> lock(configMutex_);
        return deviceInfo;
    }

    void DeviceEngine::audioDeviceIOCallbackWithContext(const float* const* inputChannelData,
                                                        int numInputChannels,
                                                        float* const* outputChannelData,
                                                        int numOutputChannels,
                                                        int numSamples,
                                                        const juce::AudioIODeviceCallbackContext& context)
    {
        juce::ignoreUnused(context);
        clearOutputs(outputChannelData, numOutputChannels, numSamples);

        if (auto* w = recInPtr_.load(); w != nullptr && inputChannelData != nullptr && numInputChannels >= 1)
        {
            const float* ch[2] = { inputChannelData[0], numInputChannels > 1 ? inputChannelData[1] : inputChannelData[0] };
            if (ch[0] != nullptr && ch[1] != nullptr)
                w->write(ch, numSamples);
        }

        // ASIO/WASAPI may supply a high-resolution host timestamp; forward it
        // so time-aware plugins (delays, sync) can lock to the hardware clock.
        const std::uint64_t* hostTimeNs = (context.hostTimeNs != nullptr) ? context.hostTimeNs : nullptr;

        auto state = processingState_.load(std::memory_order_acquire);
        if (! state || numSamples <= 0 || state->engineBuffer.getNumChannels() == 0)
            return;

        const int channels = state->engineBuffer.getNumChannels();

        const auto writeOutputRecording = [&]
        {
            if (auto* w = recOutPtr_.load(); w != nullptr && outputChannelData != nullptr && numOutputChannels >= 2
                && outputChannelData[0] != nullptr && outputChannelData[1] != nullptr)
            {
                const float* ch[2] = { outputChannelData[0], outputChannelData[1] };
                w->write(ch, numSamples);
            }
        };

        // Direct path: no sample-rate conversion needed and the callback has
        // exactly one engine block, so process it in place (no FIFO delay).
        if (state->directPath && numSamples == state->engineBlockSize)
        {
            for (int ch = 0; ch < channels; ++ch)
            {
                auto* dest = state->engineBuffer.getWritePointer(ch);
                const float* source = (inputChannelData != nullptr && ch < numInputChannels) ? inputChannelData[ch] : nullptr;
                if (source != nullptr)
                    juce::FloatVectorOperations::copy(dest, source, numSamples);
                else
                    juce::FloatVectorOperations::clear(dest, numSamples);
            }

            auto directGraph = graphEngine.load();
            if (directGraph && directGraph->process(state->engineBuffer, hostTimeNs) > 0)
            {
                for (int ch = 0; ch < numOutputChannels && ch < channels; ++ch)
                    if (outputChannelData != nullptr && outputChannelData[ch] != nullptr)
                        juce::FloatVectorOperations::copy(outputChannelData[ch], state->engineBuffer.getReadPointer(ch), numSamples);
            }

            writeOutputRecording();
            return;
        }

        for (int ch = 0; ch < channels; ++ch)
        {
            const float* source = (inputChannelData != nullptr && ch < numInputChannels && inputChannelData[ch] != nullptr)
                ? inputChannelData[ch]
                : nullptr;
            state->inputPointerScratch[static_cast<size_t>(ch)] = source;

            float* dest = (outputChannelData != nullptr && ch < numOutputChannels)
                ? outputChannelData[ch]
                : nullptr;
            state->outputPointerScratch[static_cast<size_t>(ch)] = dest;

            state->engineWritePointers[static_cast<size_t>(ch)] = state->engineBuffer.getWritePointer(ch);
            state->engineReadPointers[static_cast<size_t>(ch)] = state->engineBuffer.getReadPointer(ch);
        }

        state->inputResampler.push(state->inputPointerScratch.data(), numSamples);

        auto graph = graphEngine.load();
        const int engineBlockSize = std::max(1, state->engineBlockSize);

        while (state->inputResampler.canProcess(engineBlockSize))
        {
            state->inputResampler.process(state->engineWritePointers.data(), engineBlockSize);

            int produced = engineBlockSize;

            if (graph)
            {
                produced = graph->process(state->engineBuffer, hostTimeNs);
                if (produced <= 0)
                {
                    state->engineBuffer.clear();
                    break;
                }
            }
            else
            {
                state->engineBuffer.clear();
            }

            state->outputResampler.push(state->engineReadPointers.data(), produced);
        }

        const int produced = state->outputResampler.process(state->outputPointerScratch.data(), numSamples);
        if (produced < numSamples)
        {
            for (int ch = 0; ch < numOutputChannels; ++ch)
            {
                if (outputChannelData != nullptr && outputChannelData[ch] != nullptr)
                    juce::FloatVectorOperations::clear(outputChannelData[ch] + produced, numSamples - produced);
            }
        }

        writeOutputRecording();
    }

    void DeviceEngine::audioDeviceAboutToStart(juce::AudioIODevice* device)
    {
        if (device == nullptr)
            return;

        DeviceInfo info;
        info.sampleRate = device->getCurrentSampleRate();
        info.blockSize = device->getCurrentBufferSizeSamples();
        info.inputChannels = device->getActiveInputChannels().countNumberOfSetBits();
        info.outputChannels = device->getActiveOutputChannels().countNumberOfSetBits();
        setDeviceInfo(info);
        startRecording(info.sampleRate);

        // The device (re)start is the safe moment to prepare the graph: it
        // happens on the device thread before audio runs, and is not racing
        // with a background session restore the way a preferences change
        // callback would. setEngineFormat above invalidated the runtime, so we
        // rebuild it here.
        if (auto graph = graphEngine.load())
        {
            graph->prepare();
        }
    }

    void DeviceEngine::audioDeviceStopped()
    {
        stopRecording();
        EngineConfig cfg;
        DeviceInfo info;
        {
            const std::lock_guard<std::mutex> lock(configMutex_);
            cfg = engineConfig;
            info = deviceInfo;
        }

        rebuildProcessingState(cfg, info);
    }

    std::shared_ptr<DeviceEngine::ProcessingState> DeviceEngine::buildProcessingState(const EngineConfig& cfg,
                                                                                       const DeviceInfo& info) const
    {
        auto state = std::make_shared<ProcessingState>();

        const int numChannels = std::max(2, std::max(info.inputChannels, info.outputChannels));
        const int engineBlockSize = std::max(1, cfg.blockSize);
        const int deviceBlockSize = std::max(1, info.blockSize);

        state->engineBlockSize = engineBlockSize;
        state->directPath = std::abs(info.sampleRate - cfg.sampleRate) < 0.5 && deviceBlockSize == engineBlockSize;
        state->engineBuffer.setSize(numChannels, engineBlockSize, false, false, true);

        state->inputPointerScratch.resize(static_cast<size_t>(numChannels));
        state->outputPointerScratch.resize(static_cast<size_t>(numChannels));
        state->engineWritePointers.resize(static_cast<size_t>(numChannels));
        state->engineReadPointers.resize(static_cast<size_t>(numChannels));

        const int inputChunk = std::max(deviceBlockSize, engineBlockSize) * 2;
        const double deviceToEngine = safeRatio(info.sampleRate, cfg.sampleRate);
        state->inputResampler.prepare(numChannels, deviceToEngine, inputChunk, engineBlockSize,
                                      resamplerQualityFromIndex(cfg.resamplerQuality), resamplerMargin);
        state->inputResampler.reset();

        const int outputChunk = std::max(deviceBlockSize, engineBlockSize) * 2;
        const double engineToDevice = safeRatio(cfg.sampleRate, info.sampleRate);
        state->outputResampler.prepare(numChannels, engineToDevice, engineBlockSize, outputChunk,
                                       resamplerQualityFromIndex(cfg.resamplerQuality), resamplerMargin);
        state->outputResampler.reset();

        return state;
    }

    void DeviceEngine::rebuildProcessingState(const EngineConfig& cfg, const DeviceInfo& info)
    {
        processingState_.store(buildProcessingState(cfg, info), std::memory_order_release);
    }

    void DeviceEngine::clearOutputs(float* const* outputChannelData, int numOutputChannels, int numSamples)
    {
        if (outputChannelData == nullptr || numSamples <= 0)
            return;

        for (int ch = 0; ch < numOutputChannels; ++ch)
        {
            if (auto* dest = outputChannelData[ch])
                juce::FloatVectorOperations::clear(dest, numSamples);
        }
    }
}
