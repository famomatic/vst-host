// Connects the host's Voicemeeter callback bridge to a running Voicemeeter with
// one or more processing lanes and checks that audio flows through each of them.
//
// Usage: VmProbe <lanes> [seconds] [wavToPlayIntoVAIO]
//   lanes: comma separated "strip[:gain]" (0-based strip index, e.g. "5:0.5,6:2")
// Each lane gets its own graph (In -> Gain -> Out) and engine, like the host does.
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_audio_formats/juce_audio_formats.h>

#include <cmath>
#include <iostream>

#include "audio/DeviceEngine.h"
#include "audio/VoicemeeterBridge.h"
#include "graph/GraphEngine.h"
#include "graph/Nodes/AudioIn.h"
#include "graph/Nodes/AudioOut.h"
#include "graph/Nodes/GainNode.h"

namespace
{
struct ProbeLane
{
    int strip = 0;
    float gain = 1.0f;
    std::shared_ptr<host::graph::GraphEngine> graph;
    std::unique_ptr<host::audio::DeviceEngine> engine;
};
}

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    const juce::String spec = argc > 1 ? argv[1] : "0";
    const int seconds = argc > 2 ? std::atoi(argv[2]) : 8;

    std::cout << "Voicemeeter installed: " << host::audio::VoicemeeterBridge::isInstalled() << "\n";

    using namespace host::graph;
    std::vector<std::unique_ptr<ProbeLane>> lanes;
    for (const auto& token : juce::StringArray::fromTokens(spec, ",", ""))
    {
        auto lane = std::make_unique<ProbeLane>();
        lane->strip = token.upToFirstOccurrenceOf(":", false, false).getIntValue();
        lane->gain = token.contains(":") ? token.fromFirstOccurrenceOf(":", false, false).getFloatValue() : 1.0f;

        lane->graph = std::make_shared<GraphEngine>();
        const auto inId = lane->graph->addNode(std::make_unique<nodes::AudioInNode>());
        const auto outId = lane->graph->addNode(std::make_unique<nodes::AudioOutNode>());
        auto gainNode = std::make_unique<nodes::GainNode>();
        gainNode->setGain(lane->gain);
        const auto gainId = lane->graph->addNode(std::move(gainNode));
        lane->graph->connect(inId, gainId);
        lane->graph->connect(gainId, outId);
        lane->graph->setIO(inId, outId);

        lane->engine = std::make_unique<host::audio::DeviceEngine>();
        lane->engine->setGraph(lane->graph);
        lanes.push_back(std::move(lane));
    }

    host::audio::VoicemeeterBridge bridge;
    bridge.onFormat = [&](double rate, int frame)
    {
        std::cout << "format from Voicemeeter: " << rate << " Hz, frame " << frame << " samples\n" << std::flush;
        for (auto& lane : lanes)
        {
            auto cfg = lane->engine->getEngineConfig();
            cfg.sampleRate = rate;
            cfg.blockSize = frame;
            lane->engine->setEngineConfig(cfg);
            host::audio::DeviceInfo info;
            info.sampleRate = rate; info.blockSize = frame; info.inputChannels = 2; info.outputChannels = 2;
            lane->engine->setDeviceInfo(info);
            lane->graph->setEngineFormat(rate, frame);
            lane->graph->prepare();
        }
        bridge.setReady(rate, frame);
    };

    // Optional test signal: play a wav into the "Voicemeeter Input" (VAIO) device
    // so a virtual-input strip carries audio.
    juce::AudioDeviceManager playDevices;
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReaderSource> playSource;
    juce::AudioSourcePlayer player;
    if (argc > 3)
    {
        std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(juce::File(argv[3])));
        if (reader != nullptr)
        {
            playSource = std::make_unique<juce::AudioFormatReaderSource>(reader.release(), true);
            playSource->setLooping(true);
            player.setSource(playSource.get());

            playDevices.initialise(0, 2, nullptr, false);
            juce::String outputName;
            if (auto* type = playDevices.getCurrentDeviceTypeObject())
                for (const auto& name : type->getDeviceNames(false))
                    if (name.containsIgnoreCase("Voicemeeter Input"))
                        outputName = name;
            if (outputName.isNotEmpty())
            {
                auto setup = playDevices.getAudioDeviceSetup();
                setup.outputDeviceName = outputName;
                setup.inputDeviceName = {};
                setup.useDefaultInputChannels = false;
                playDevices.setAudioDeviceSetup(setup, true);
                playDevices.addAudioCallback(&player);
                std::cout << "playing test signal into: " << outputName << "\n";
            }
        }
    }

    std::vector<host::audio::VoicemeeterBridge::Lane> bridgeLanes;
    for (auto& lane : lanes)
        bridgeLanes.push_back({ lane->strip, lane->engine.get() });

    bridge.setBufferFrames(juce::SystemStats::getEnvironmentVariable("PROBE_BUFFER", "0").getIntValue());
    const auto error = bridge.start(bridgeLanes);
    if (error.isNotEmpty())
    {
        std::cout << "start failed: " << error << "\n";
        return 1;
    }
    std::cout << "callback registered, " << lanes.size() << " lane(s), running " << seconds << " s...\n" << std::flush;

    for (int t = 0; t < seconds; ++t)
    {
        juce::MessageManager::getInstance()->runDispatchLoopUntil(1000);
        std::cout << "  t=" << t + 1 << "s";
        for (size_t i = 0; i < lanes.size(); ++i)
        {
            const auto stats = bridge.takeStats(i);
            std::cout << "  | strip " << lanes[i]->strip << " (gain " << lanes[i]->gain << "): processed " << stats.processed
                      << " passed " << stats.passedThrough << " underrun " << stats.underruns << " peak " << stats.peakIn << " -> " << stats.peakOut;
        }
        std::cout << "\n" << std::flush;
    }

    bridge.stop();
    playDevices.removeAudioCallback(&player);
    player.setSource(nullptr);
    std::cout << "stopped\n";
    return 0;
}
