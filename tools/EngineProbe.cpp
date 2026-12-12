// Drives the real DeviceEngine + GraphEngine with a wav file as fake device
// input (96 kHz / 960-sample callbacks, paced in real time) so the whole app
// audio path can be checked without an audio device or microphone.
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>
#include <cmath>
#include <thread>
#include <iostream>
#include <vector>

#include "audio/DeviceEngine.h"
#include "graph/GraphEngine.h"
#include "graph/Nodes/AudioIn.h"
#include "graph/Nodes/AudioOut.h"
#include "graph/Nodes/VstFx.h"
#include "host/PluginHost.h"

using Buf = juce::AudioBuffer<float>;

namespace
{
Buf readWav(const juce::File& f, double& sr)
{
    juce::AudioFormatManager fm;
    fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r(fm.createReaderFor(f));
    if (r == nullptr) return {};
    sr = r->sampleRate;
    Buf b(2, (int) r->lengthInSamples);
    r->read(&b, 0, (int) r->lengthInSamples, 0, true, true);
    if (r->numChannels == 1) b.copyFrom(1, 0, b, 0, 0, b.getNumSamples());
    return b;
}

void writeWav(const Buf& b, double sr, const juce::File& f)
{
    f.deleteFile();
    juce::WavAudioFormat fmt;
    std::unique_ptr<juce::FileOutputStream> os(f.createOutputStream());
    if (os == nullptr) return;
    std::unique_ptr<juce::AudioFormatWriter> w(fmt.createWriterFor(os.get(), sr, (unsigned) b.getNumChannels(), 24, {}, 0));
    if (w != nullptr) { os.release(); w->writeFromAudioSampleBuffer(b, 0, b.getNumSamples()); }
}

// Best-lag gain-fitted match (dB) of y against x on channel 0, middle half of the signal.
double match(const Buf& x, const Buf& y, int& lagOut)
{
    const int n = std::min(x.getNumSamples(), y.getNumSamples());
    const int skip = n / 4, len = n / 2;
    const float* a = x.getReadPointer(0);
    const float* b = y.getReadPointer(0);
    double best = -1e30; int bestLag = 0;
    for (int lag = -30000; lag <= 30000; ++lag)
    {
        double xy = 0, yy = 0;
        for (int i = skip; i < skip + len; i += 4)
        {
            const int j = i + lag;
            if (j < 0 || j >= n) continue;
            xy += a[i] * b[j]; yy += b[j] * b[j];
        }
        const double score = yy > 0 ? xy / std::sqrt(yy) : 0;
        if (score > best) { best = score; bestLag = lag; }
    }
    lagOut = bestLag;
    double xx = 0, xy = 0, yy = 0;
    for (int i = skip; i < skip + len; ++i)
    {
        const int j = i + bestLag;
        if (j < 0 || j >= n) continue;
        xx += a[i] * a[i]; xy += a[i] * b[j]; yy += b[j] * b[j];
    }
    const double g = yy > 0 ? xy / yy : 0;
    double res = 0;
    for (int i = skip; i < skip + len; ++i)
    {
        const int j = i + bestLag;
        if (j < 0 || j >= n) continue;
        const double d = a[i] - g * b[j]; res += d * d;
    }
    return 10 * std::log10((xx + 1e-20) / (res + 1e-20));
}

Buf runChain(host::plugin::PluginLoader& loader, const std::vector<host::plugin::PluginInfo>& plugins,
             const Buf& in, double rate, int block)
{
    using namespace host::graph;
    auto graph = std::make_shared<GraphEngine>();
    const auto inId = graph->addNode(std::make_unique<nodes::AudioInNode>());
    auto prev = inId;
    for (const auto& info : plugins)
    {
        auto inst = loader.load(info);
        if (! inst) { std::cerr << "load failed " << info.name << "\n"; return {}; }
        auto id = graph->addNode(std::make_unique<nodes::VstFxNode>(std::move(inst), info.name, info));
        graph->connect(prev, id);
        prev = id;
    }
    const auto outId = graph->addNode(std::make_unique<nodes::AudioOutNode>());
    graph->connect(prev, outId);
    graph->setIO(inId, outId);

    host::audio::DeviceEngine engine;
    host::audio::EngineConfig cfg; cfg.sampleRate = rate; cfg.blockSize = block; cfg.resamplerQuality = 2; cfg.pdcEnabled = juce::SystemStats::getEnvironmentVariable("PROBE_PDC", "1") != "0";
    engine.setEngineConfig(cfg);
    host::audio::DeviceInfo di; di.sampleRate = rate; di.blockSize = block; di.inputChannels = 2; di.outputChannels = 2;
    engine.setDeviceInfo(di);
    engine.setGraph(graph);   // prepares the graph with the engine format

    // PROBE_REPREPARE=1: re-prepare the graph from another thread while audio is
    // running, like connecting a wire in the editor does.
    std::atomic<bool> stopRe { false };
    std::atomic<int> reCount { 0 };
    std::atomic<bool> reDone { false };
    std::thread reprepare;
    if (juce::SystemStats::getEnvironmentVariable("PROBE_REPREPARE", "0") == "1")
        reprepare = std::thread([&]
        {
            while (! stopRe.load())
            {
                juce::Thread::sleep(600);
                graph->prepare();
                ++reCount;
            }
            reDone.store(true);
        });

    Buf out(2, in.getNumSamples()); out.clear();
    juce::AudioIODeviceCallbackContext ctx {};
    for (int pos = 0; pos + block <= in.getNumSamples(); pos += block)
    {
        const float* ip[2] = { in.getReadPointer(0) + pos, in.getReadPointer(1) + pos };
        float* op[2] = { out.getWritePointer(0) + pos, out.getWritePointer(1) + pos };
        engine.audioDeviceIOCallbackWithContext(ip, 2, op, 2, block, ctx);
        juce::MessageManager::getInstance()->runDispatchLoopUntil((int) (1000.0 * block / rate));
    }
    stopRe.store(true);
    if (reprepare.joinable())
    {
        // Keep dispatching messages while the re-prepare thread finishes: VST3
        // prepareToPlay takes the message-manager lock.
        while (! reDone.load())
            juce::MessageManager::getInstance()->runDispatchLoopUntil(20);
        reprepare.join();
    }
    if (reCount.load() > 0)
        std::cout << "  (" << reCount.load() << " re-prepares during playback)\n";
    juce::MessageManager::getInstance()->runDispatchLoopUntil(300);
    return out;
}
} // namespace

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    const juce::File wav(argc > 1 ? argv[1] : "yt20.wav");
    double sr = 96000.0;
    Buf in = readWav(wav, sr);
    if (in.getNumSamples() == 0) { std::cerr << "cannot read wav\n"; return 1; }
    const int block = 960;
    std::cout << "input " << wav.getFileName() << " " << sr << " Hz, " << in.getNumSamples() / sr << " s\n";

    host::plugin::PluginLoader loader;
    host::plugin::PluginInfo gate, clear;
    gate.path = "C:/Program Files/Common Files/VST3/videophile/Basic Noise Gate.vst3"; gate.name = "Basic Noise Gate";
    clear.path = "C:/Program Files/Common Files/VST3/Clear.vst3"; clear.name = "Clear";

    struct Case { const char* name; std::vector<host::plugin::PluginInfo> chain; };
    const Case cases[] = {
        { "In->Out",                  {} },
        { "In->NoiseGate->Out",       { gate } },
        { "In->Clear->Out",           { clear } },
        { "In->NoiseGate->Clear->Out",{ gate, clear } },
    };
    int idx = 0;
    const int only = juce::SystemStats::getEnvironmentVariable("PROBE_ONLY", "-1").getIntValue();
    for (const auto& c : cases)
    {
        if (only >= 0 && (&c - cases) != only) { ++idx; continue; }
        Buf out = runChain(loader, c.chain, in, sr, block);
        if (out.getNumSamples() == 0) continue;
        int lag = 0;
        const double db = match(in, out, lag);
        std::cout << c.name << ": rmsL " << out.getRMSLevel(0, 0, out.getNumSamples())
                  << " rmsR " << out.getRMSLevel(1, 0, out.getNumSamples())
                  << "  match-vs-input " << db << " dB  latency " << lag << " samples (" << lag * 1000.0 / sr << " ms)\n";
        writeWav(out, sr, juce::File::getCurrentWorkingDirectory().getChildFile("engine_" + juce::String(idx) + ".wav"));
        ++idx;
    }
    return 0;
}
