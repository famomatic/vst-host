#include "host/PluginHost.h"

#include <algorithm>
#include <cstring>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>

#include "audio/Resampler.h"

namespace host::plugin
{
namespace
{
    [[nodiscard]] juce::String pathToString(const std::filesystem::path& path)
    {
        if (path.empty())
            return {};

        const auto asUtf8 = path.generic_u8string();
        return juce::String::fromUTF8(reinterpret_cast<const char*>(asUtf8.data()),
                                      static_cast<int>(asUtf8.size()));
    }

    // 8th-order Butterworth low-pass (4 cascaded biquads) used as the
    // anti-alias / anti-image filter around the host<->plugin rate conversion.
    // The JUCE interpolators do not band-limit, so without this anything above
    // the plugin's Nyquist folds back into the audible band when decimating.
    class AntiAliasFilter
    {
    public:
        void prepare(double sampleRate, double cutoffHz, int numChannels)
        {
            constexpr int kOrder = 8;
            const double w0 = 2.0 * juce::MathConstants<double>::pi * cutoffHz / sampleRate;
            const double cosw = std::cos(w0), sinw = std::sin(w0);
            for (int k = 0; k < kStages; ++k)
            {
                const double q = 1.0 / (2.0 * std::sin(juce::MathConstants<double>::pi * (2 * k + 1) / (2.0 * kOrder)));
                const double alpha = sinw / (2.0 * q);
                const double a0 = 1.0 + alpha;
                coeffs[k] = { (1.0 - cosw) / 2.0 / a0, (1.0 - cosw) / a0, (1.0 - cosw) / 2.0 / a0,
                              -2.0 * cosw / a0, (1.0 - alpha) / a0 };
            }
            state.assign(static_cast<size_t>(numChannels) * kStages, {});
            channels = numChannels;
        }

        void process(float* const* data, int numChannels, int numSamples) noexcept
        {
            for (int c = 0; c < std::min(numChannels, channels); ++c)
            {
                float* x = data[c];
                for (int k = 0; k < kStages; ++k)
                {
                    const auto& co = coeffs[static_cast<size_t>(k)];
                    auto& st = state[static_cast<size_t>(c) * kStages + static_cast<size_t>(k)];
                    for (int i = 0; i < numSamples; ++i)
                    {
                        const double in = x[i];
                        const double out = co.b0 * in + st.z1;
                        st.z1 = co.b1 * in - co.a1 * out + st.z2;
                        st.z2 = co.b2 * in - co.a2 * out;
                        x[i] = static_cast<float>(out);
                    }
                }
            }
        }

    private:
        static constexpr int kStages = 4;
        struct Coeffs { double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };
        struct State { double z1 = 0, z2 = 0; };
        std::array<Coeffs, kStages> coeffs {};
        std::vector<State> state;
        int channels { 0 };
    };

    // Wraps a juce::AudioPluginInstance behind the host::plugin::PluginInstance
    // interface, so the graph nodes, persistence and GUI keep working without
    // knowing that JUCE now owns the plugin lifecycle. The editor component is
    // created via AudioProcessor::createEditorIfNeeded() - exactly what LightHost
    // does - so JUCE handles all the IPlugView / effEditOpen sizing internally.
    class JucePluginInstance final : public PluginInstance
    {
    public:
        explicit JucePluginInstance(std::unique_ptr<juce::AudioPluginInstance> instanceIn,
                                    const PluginInfo& info)
            : instance(std::move(instanceIn))
        {
            if (instance != nullptr)
            {
                juce::PluginDescription desc;
                instance->fillInPluginDescription(desc);
                storedInfo = info;
                if (storedInfo.id.empty())
                    storedInfo.id = desc.fileOrIdentifier.toStdString();
                if (storedInfo.name.empty())
                    storedInfo.name = desc.name.toStdString();
            }
        }

        void prepare(double sr, int block) override
        {
            if (! instance)
                return;

            // prepare() reallocates the resamplers/buffers and calls the plug-in's
            // prepareToPlay, so the worker thread must be stopped before anything
            // is touched. It is restarted at the end. (Re-preparing happens on
            // every graph change, e.g. connecting a wire.)
            stopWorker();
            prepared = false;

            // Many plugins (e.g. speech/AI enhancers) only behave correctly at
            // 44.1/48 kHz. The host may run at a higher rate, so run the plugin
            // at a capped native rate and resample around it.
            // Rate cap from config.json (0 = none); VSTHOST_PLUGIN_RATE overrides it.
            double maxRate = gPluginMaxSampleRate.load();
            if (const auto envRate = juce::SystemStats::getEnvironmentVariable("VSTHOST_PLUGIN_RATE", {}); envRate.getDoubleValue() > 0.0)
                maxRate = envRate.getDoubleValue();
            nativeRate = (maxRate > 0.0 && sr > maxRate + 0.5) ? maxRate : sr;
            hostRate = sr;
            hostBlock = block;
            resampling = std::abs(nativeRate - sr) > 0.5;
            pluginBlock = resampling ? juce::jmax(1, juce::roundToInt(block * nativeRate / sr)) : block;

            instance->setRateAndBufferSizeDetails(nativeRate, pluginBlock);
            instance->prepareToPlay(nativeRate, pluginBlock);

            prepared = true;
            const int inCh = instance->getTotalNumInputChannels();
            const int outCh = instance->getTotalNumOutputChannels();
            const int maxCh = juce::jmax(inCh, outCh, 1);
            processBuffer.setSize(maxCh, pluginBlock);
            primeSamples = 0;

            if (resampling)
            {
                hostBuffer.setSize(maxCh, block);
                hostPointers.assign(static_cast<size_t>(maxCh), nullptr);
                pluginPointers.assign(static_cast<size_t>(maxCh), nullptr);
                for (int c = 0; c < maxCh; ++c)
                    pluginPointers[static_cast<size_t>(c)] = processBuffer.getWritePointer(c);

                constexpr auto quality = host::audio::ResamplerQuality::lagrange;
                downResampler.prepare(maxCh, sr / nativeRate, block * 2, pluginBlock, quality);
                upResampler.prepare(maxCh, nativeRate / sr, pluginBlock * 2, block, quality);
                downResampler.reset();
                upResampler.reset();

                // Cutoff just under the plugin's Nyquist.
                const double cutoff = 0.45 * nativeRate;
                preFilter.prepare(sr, cutoff, maxCh);
                postFilter.prepare(sr, cutoff, maxCh);

                // Pre-fill the output FIFO so the first callbacks don't underrun.
                primeSamples = block;
                upResampler.push(nullptr, primeSamples);
            }

            asyncBlocks = gPluginAsyncBlocks.load();
            if (const auto env = juce::SystemStats::getEnvironmentVariable("VSTHOST_PLUGIN_ASYNC", {}); env.isNotEmpty())
                asyncBlocks = env == "1" ? 4 : (env == "0" ? 0 : env.getIntValue());
            asyncBlocks = juce::jlimit(0, 16, asyncBlocks);

            if (asyncBlocks > 0)
                startWorker(block);
            else
                stopWorker();
        }

        ~JucePluginInstance() override { stopWorker(); }

        void startWorker(int block)
        {
            stopWorker();
            const int cap = asyncBlocks + 4;
            inSlots.assign(static_cast<size_t>(cap), {});
            outSlots.assign(static_cast<size_t>(cap), {});
            for (auto& sl : inSlots) { sl.buf.setSize(kSlotChannels, block); sl.buf.clear(); }
            for (auto& sl : outSlots) { sl.buf.setSize(kSlotChannels, block); sl.buf.clear(); }
            inFifo.setTotalSize(cap);
            outFifo.setTotalSize(cap);
            inFifo.reset();
            outFifo.reset();

            // Pre-fill silence: this is the latency/headroom the FIFO provides.
            for (int i = 0; i < asyncBlocks; ++i)
            {
                int s1 = 0, n1 = 0, s2 = 0, n2 = 0;
                outFifo.prepareToWrite(1, s1, n1, s2, n2);
                outSlots[static_cast<size_t>(s1)].frames = block;
                outSlots[static_cast<size_t>(s1)].channels = kSlotChannels;
                outFifo.finishedWrite(1);
            }

            asyncActive = true;
            worker = std::make_unique<Worker>(*this);
            worker->startThread(juce::Thread::Priority::high);
        }

        void stopWorker()
        {
            asyncActive = false;
            if (worker != nullptr)
            {
                worker->signalThreadShouldExit();
                workerWake.signal();
                worker->stopThread(2000);
                worker.reset();
            }
        }

        void workerLoop()
        {
            while (! worker->threadShouldExit())
            {
                int s1 = 0, n1 = 0, s2 = 0, n2 = 0;
                inFifo.prepareToRead(1, s1, n1, s2, n2);
                if (n1 == 0)
                {
                    workerWake.wait(50);
                    continue;
                }

                auto& inSlot = inSlots[static_cast<size_t>(s1)];

                // Wait for a free output slot (audio thread drains one per block).
                int o1 = 0, on1 = 0, o2 = 0, on2 = 0;
                outFifo.prepareToWrite(1, o1, on1, o2, on2);
                while (on1 == 0 && ! worker->threadShouldExit())
                {
                    juce::Thread::sleep(1);
                    outFifo.prepareToWrite(1, o1, on1, o2, on2);
                }
                if (on1 == 0)
                    break;

                auto& outSlot = outSlots[static_cast<size_t>(o1)];
                float* ip[kSlotChannels];
                float* op[kSlotChannels];
                for (int c = 0; c < kSlotChannels; ++c)
                {
                    ip[c] = inSlot.buf.getWritePointer(c);
                    op[c] = outSlot.buf.getWritePointer(c);
                }
                processSync(ip, juce::jmax(1, inSlot.channels), op, juce::jmax(1, inSlot.channels), inSlot.frames);
                outSlot.frames = inSlot.frames;
                outSlot.channels = juce::jmax(1, inSlot.channels);

                inFifo.finishedRead(1);
                outFifo.finishedWrite(1);
            }
        }

        // Runs the plugin for one host-rate block on the calling thread.
        void processSync(float** in, int inCh, float** out, int outCh, int numFrames)
        {
            if (! instance || ! prepared)
                return;

            // Channels are mapped host<->plugin so a channel count mismatch
            // (mono plugin on a stereo bus, or the reverse) still routes audio.
            const int maxCh = resampling ? static_cast<int>(hostPointers.size())
                                         : juce::jmax(inCh, outCh, 1);

            // Work buffer at host rate: the plugin's own buffer when no
            // resampling is needed, otherwise a separate host-rate buffer.
            auto& work = resampling ? hostBuffer : processBuffer;
            if (work.getNumChannels() < maxCh || work.getNumSamples() < numFrames)
                work.setSize(maxCh, juce::jmax(numFrames, work.getNumSamples()));

            // Clear first so channels without a host source come out silent.
            work.clear();

            const int pluginInCh = instance->getTotalNumInputChannels();
            const int pluginOutCh = instance->getTotalNumOutputChannels();

            for (int c = 0; c < maxCh; ++c)
            {
                // Extra plugin inputs (plugin stereo, host mono) re-read the
                // single host channel; missing host channels stay silent.
                const int srcCh = inCh > 0 ? (c % inCh) : 0;
                if (in != nullptr && srcCh < inCh && in[srcCh] != nullptr)
                    std::memcpy(work.getWritePointer(c), in[srcCh],
                                static_cast<std::size_t>(numFrames) * sizeof(float));
            }

            juce::MidiBuffer midi;
            if (resampling)
            {
                for (int c = 0; c < maxCh; ++c)
                    hostPointers[static_cast<size_t>(c)] = hostBuffer.getWritePointer(c);

                preFilter.process(hostPointers.data(), maxCh, numFrames);
                downResampler.push(hostPointers.data(), numFrames);
                while (downResampler.canProcess(pluginBlock))
                {
                    downResampler.process(pluginPointers.data(), pluginBlock);
                    juce::AudioBuffer<float> view(pluginPointers.data(), maxCh, pluginBlock);
                    instance->processBlock(view, midi);
                    midi.clear();
                    upResampler.push(pluginPointers.data(), pluginBlock);
                }
                upResampler.process(hostPointers.data(), numFrames);
                postFilter.process(hostPointers.data(), maxCh, numFrames);
            }
            else
            {
                instance->processBlock(processBuffer, midi);
            }

            // Copy plugin outputs back onto the host output channels. If the
            // plugin produces fewer channels than the host wants, the extra
            // host outputs are filled from the last plugin output so a mono
            // plugin still drives both speakers instead of one going silent.
            for (int c = 0; c < outCh; ++c)
            {
                if (out == nullptr || out[c] == nullptr)
                    continue;
                const int dstCh = pluginOutCh > 0 ? (c % pluginOutCh) : 0;
                if (dstCh < work.getNumChannels())
                    std::memcpy(out[c], work.getReadPointer(dstCh),
                                static_cast<std::size_t>(numFrames) * sizeof(float));
                else
                    std::memset(out[c], 0, static_cast<std::size_t>(numFrames) * sizeof(float));
            }
        }

        // Audio-thread entry point. Heavy plugins (AI enhancers etc.) have
        // bursty per-block cost that can exceed the device callback budget.
        // So the plugin runs on a worker thread: the callback only hands over
        // an input block and takes a finished output block from a FIFO that
        // was pre-filled with asyncBlocks silent blocks. That FIFO depth is
        // the spike tolerance and is reported as plugin latency (PDC aligns it).
        void process(float** in, int inCh, float** out, int outCh, int numFrames) override
        {
            if (! instance || ! prepared)
                return;

            if (! asyncActive)
            {
                processSync(in, inCh, out, outCh, numFrames);
                return;
            }

            const int chIn = juce::jmin(inCh, kSlotChannels);
            int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
            inFifo.prepareToWrite(1, start1, size1, start2, size2);
            if (size1 > 0)
            {
                auto& slot = inSlots[static_cast<size_t>(start1)];
                slot.frames = juce::jmin(numFrames, slot.buf.getNumSamples());
                slot.channels = chIn;
                for (int c = 0; c < chIn; ++c)
                    if (in != nullptr && in[c] != nullptr)
                        std::memcpy(slot.buf.getWritePointer(c), in[c],
                                    static_cast<std::size_t>(slot.frames) * sizeof(float));
                inFifo.finishedWrite(1);
                workerWake.signal();
            }

            const int chOut = juce::jmin(outCh, kSlotChannels);
            outFifo.prepareToRead(1, start1, size1, start2, size2);
            if (size1 > 0)
            {
                const auto& slot = outSlots[static_cast<size_t>(start1)];
                const int frames = juce::jmin(numFrames, slot.frames);
                for (int c = 0; c < outCh; ++c)
                {
                    if (out == nullptr || out[c] == nullptr)
                        continue;
                    if (c < chOut && slot.channels > 0)
                    {
                        std::memcpy(out[c], slot.buf.getReadPointer(juce::jmin(c, slot.channels - 1)),
                                    static_cast<std::size_t>(frames) * sizeof(float));
                        if (frames < numFrames)
                            std::memset(out[c] + frames, 0, static_cast<std::size_t>(numFrames - frames) * sizeof(float));
                    }
                    else
                        std::memset(out[c], 0, static_cast<std::size_t>(numFrames) * sizeof(float));
                }
                outFifo.finishedRead(1);
            }
            else
            {
                // Worker missed its deadline: output silence for this block.
                for (int c = 0; c < outCh; ++c)
                    if (out != nullptr && out[c] != nullptr)
                        std::memset(out[c], 0, static_cast<std::size_t>(numFrames) * sizeof(float));
            }
        }

        [[nodiscard]] int latencySamples() const override
        {
            if (! instance)
                return 0;
            const int latency = instance->getLatencySamples();
            const int asyncLatency = asyncActive ? asyncBlocks * hostBlock : 0;
            if (! resampling)
                return latency + asyncLatency;
            // Plugin latency is in native-rate samples; add the resampler FIFO.
            return juce::roundToInt(latency * hostRate / nativeRate) + primeSamples + 16 + asyncLatency;
        }

        bool getState(std::vector<std::uint8_t>& out) override
        {
            if (! instance)
                return false;

            juce::MemoryBlock block;
            instance->getStateInformation(block);
            if (block.getSize() == 0)
                return false;

            out.resize(block.getSize());
            std::memcpy(out.data(), block.getData(), block.getSize());
            return true;
        }

        bool setState(const std::uint8_t* data, std::size_t len) override
        {
            if (! instance || ! data || len == 0)
                return false;

            instance->setStateInformation(data, static_cast<int>(len));
            return true;
        }

        bool queryRuntimeInfo(PluginInfo& ioInfo) const override
        {
            if (! instance)
                return false;

            ioInfo.ins = std::max(0, instance->getTotalNumInputChannels());
            ioInfo.outs = std::max(0, instance->getTotalNumOutputChannels());
            ioInfo.latency = std::max(0, instance->getLatencySamples());
            return true;
        }

        [[nodiscard]] bool hasEditor() const override
        {
            return instance != nullptr && instance->hasEditor();
        }

        [[nodiscard]] bool isEditorResizable() const override
        {
            // JUCE editors report their own resizability; default to allowing
            // resize so the user can grow non-fixed editors. The wrapping
            // DocumentWindow honors the editor's constrainer either way.
            return true;
        }

        std::unique_ptr<juce::Component> createEditorComponent() override
        {
            if (! instance)
                return {};

            // createEditorIfNeeded returns an AudioProcessorEditor owned by the
            // caller. Wrap it so the GUI receives a plain juce::Component that
            // reports the editor's preferred size - JUCE handles all the native
            // view attach/sizing that previously broke Fresh Air / LUveler.
            std::unique_ptr<juce::AudioProcessorEditor> editor(instance->createEditorIfNeeded());
            if (! editor)
                return {};

            return std::unique_ptr<juce::Component>(editor.release());
        }

    private:
        std::unique_ptr<juce::AudioPluginInstance> instance;
        int asyncBlocks { 0 };   // FIFO depth = spike tolerance (and latency) in host blocks
        static constexpr int kSlotChannels = 8;

        struct Slot
        {
            juce::AudioBuffer<float> buf;
            int frames { 0 };
            int channels { 0 };
        };

        class Worker final : public juce::Thread
        {
        public:
            explicit Worker(JucePluginInstance& o) : juce::Thread("PluginWorker"), owner(o) {}
            void run() override { owner.workerLoop(); }
        private:
            JucePluginInstance& owner;
        };

        std::vector<Slot> inSlots, outSlots;
        juce::AbstractFifo inFifo { 1 }, outFifo { 1 };
        juce::WaitableEvent workerWake;
        std::unique_ptr<Worker> worker;
        std::atomic<bool> asyncActive { false };
        juce::AudioBuffer<float> processBuffer;
        juce::AudioBuffer<float> hostBuffer;
        std::vector<float*> hostPointers;
        std::vector<float*> pluginPointers;
        host::audio::BlockResampler downResampler;
        host::audio::BlockResampler upResampler;
        AntiAliasFilter preFilter, postFilter;
        double nativeRate { 0.0 };
        double hostRate { 0.0 };
        int hostBlock { 0 };
        int pluginBlock { 0 };
        int primeSamples { 0 };
        bool resampling { false };
        PluginInfo storedInfo;
        bool prepared { false };
    };
} // namespace

PluginLoader::PluginLoader()
{
    formatManager_.addDefaultFormats();
    loadDescriptionCache();
}

juce::File PluginLoader::descriptionCacheFile()
{
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
        .getChildFile("VSTHost")
        .getChildFile("plugin-description-cache.xml");
}

juce::String PluginLoader::descriptionKey(const PluginInfo& info) const
{
    return juce::String(info.format == PluginFormat::VST2 ? "VST" : "VST3") + "|" + pathToString(info.path)
           + "|" + juce::String(info.id) + "|" + juce::String(info.name);
}

void PluginLoader::loadDescriptionCache()
{
    const auto file = descriptionCacheFile();
    if (! file.existsAsFile())
        return;

    const auto xml = juce::XmlDocument::parse(file);
    if (xml == nullptr || ! xml->hasTagName("PLUGINDESCRIPTIONS"))
        return;

    const std::lock_guard<std::mutex> lock(descriptionMutex_);
    for (auto* entry : xml->getChildWithTagNameIterator("ENTRY"))
    {
        if (auto* child = entry->getFirstChildElement())
        {
            juce::PluginDescription desc;
            if (desc.loadFromXml(*child))
                descriptionCache_[entry->getStringAttribute("key")] = desc;
        }
    }
}

void PluginLoader::saveDescriptionCacheLocked() const
{
    juce::XmlElement root("PLUGINDESCRIPTIONS");
    for (const auto& [key, desc] : descriptionCache_)
    {
        auto* entry = root.createNewChildElement("ENTRY");
        entry->setAttribute("key", key);
        entry->addChildElement(desc.createXml().release());
    }

    const auto file = descriptionCacheFile();
    file.getParentDirectory().createDirectory();
    root.writeTo(file);
}

bool PluginLoader::describePlugin(const PluginInfo& info, juce::PluginDescription& outDesc) const
{
    if (info.path.empty())
        return false;

    const auto key = descriptionKey(info);
    {
        const std::lock_guard<std::mutex> lock(descriptionMutex_);
        if (const auto it = descriptionCache_.find(key); it != descriptionCache_.end())
        {
            // A rebuilt/updated plugin file invalidates the cached description.
            if (juce::File(it->second.fileOrIdentifier).getLastModificationTime() == it->second.lastFileModTime)
            {
                outDesc = it->second;
                return true;
            }
        }
    }

    const auto formats = formatManager_.getFormats();
    const auto formatName = (info.format == PluginFormat::VST2) ? "VST" : "VST3";

    for (auto* fmt : formats)
    {
        if (! fmt->getName().equalsIgnoreCase(formatName))
            continue;

        juce::OwnedArray<juce::PluginDescription> found;
        fmt->findAllTypesForFile(found, pathToString(info.path));
        if (found.isEmpty())
            continue;

        // Prefer a match by saved id/name; otherwise take the first result.
        const juce::String idStr = juce::String(info.id);
        const juce::String nameStr = juce::String(info.name);
        juce::PluginDescription* chosen = nullptr;
        for (auto* d : found)
        {
            if ((! idStr.isEmpty() && d->fileOrIdentifier == idStr)
                || (! nameStr.isEmpty() && d->descriptiveName == nameStr))
            {
                chosen = d;
                break;
            }
        }
        if (chosen == nullptr)
            chosen = found.getFirst();

        outDesc = *chosen;

        {
            const std::lock_guard<std::mutex> lock(descriptionMutex_);
            const_cast<PluginLoader*>(this)->descriptionCache_[key] = outDesc;
            saveDescriptionCacheLocked();
        }
        return true;
    }

    return false;
}

std::unique_ptr<PluginInstance> PluginLoader::load(const PluginInfo& info, juce::String* error)
{
    juce::PluginDescription desc;
    if (! describePlugin(info, desc))
    {
        // Fallback: build a description directly from the path so a plugin that
        // was never scanned (e.g. restored from a project on a fresh machine)
        // can still be loaded by file.
        desc.pluginFormatName = (info.format == PluginFormat::VST2) ? "VST" : "VST3";
        desc.fileOrIdentifier = pathToString(info.path);
        const auto pathStr = pathToString(info.path);
        desc.descriptiveName = juce::File(pathStr).getFileNameWithoutExtension();
        if (! info.name.empty())
            desc.descriptiveName = juce::String(info.name);
    }

    juce::String localError;
    auto instance = formatManager_.createPluginInstance(desc,
                                                        44100.0,
                                                        512,
                                                        localError);
    if (! instance)
    {
        juce::String message("Plugin load failed [");
        message += (info.format == PluginFormat::VST3 ? "VST3" : "VST2");
        if (! info.name.empty())
            message += " " + juce::String(info.name);
        if (! info.path.empty())
            message += " (" + pathToString(info.path) + ")";
        message += "]: " + localError;
        juce::Logger::writeToLog(message.trimEnd());

        if (error != nullptr)
            *error = localError;
        return {};
    }

    return std::make_unique<JucePluginInstance>(std::move(instance), info);
}
} // namespace host::plugin
