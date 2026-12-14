// Offline probe: feeds the same signal through a plugin directly (reference,
// like OBS: native rate, fixed small blocks) and through the host's
// PluginInstance wrapper at the host rate, then compares the results.
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <vector>

#include <cmath>
#include <iostream>

#include "host/PluginHost.h"

namespace
{
using Buf = juce::AudioBuffer<float>;

Buf makeSignal(double sr, double seconds, const juce::File& wav)
{
    if (wav.existsAsFile())
    {
        juce::AudioFormatManager fm;
        fm.registerBasicFormats();
        if (std::unique_ptr<juce::AudioFormatReader> r(fm.createReaderFor(wav)); r != nullptr)
        {
            Buf raw(2, (int) r->lengthInSamples);
            r->read(&raw, 0, (int) r->lengthInSamples, 0, true, true);
            if (r->numChannels == 1)
                raw.copyFrom(1, 0, raw, 0, 0, raw.getNumSamples());
            const double ratio = r->sampleRate / sr;
            const int n = (int) (raw.getNumSamples() / ratio);
            Buf out(2, n);
            for (int c = 0; c < 2; ++c)
            {
                juce::WindowedSincInterpolator it;
                it.process(ratio, raw.getReadPointer(c), out.getWritePointer(c), n);
            }
            return out;
        }
    }
    // Synthetic "voice": glottal-ish saw at 130 Hz with vibrato, formant-ish
    // band-pass colouring, syllable amplitude envelope, plus faint noise.
    const int n = (int) (sr * seconds);
    Buf b(2, n);
    juce::Random rnd(1);
    double ph = 0;
    float lp1 = 0, lp2 = 0;
    for (int i = 0; i < n; ++i)
    {
        const double t = i / sr;
        const double f0 = 130.0 * (1.0 + 0.03 * std::sin(2 * juce::MathConstants<double>::pi * 5 * t));
        ph += f0 / sr; ph -= std::floor(ph);
        float s = (float) (2 * ph - 1);
        lp1 += 0.15f * (s - lp1);
        lp2 += 0.5f * (lp1 - lp2);
        const float env = (float) std::pow(0.5 + 0.5 * std::sin(2 * juce::MathConstants<double>::pi * 3 * t), 2.0);
        const float v = 0.5f * (lp2 * env) + 0.002f * (rnd.nextFloat() - 0.5f);
        b.setSample(0, i, v);
        b.setSample(1, i, v);
    }
    return b;
}

Buf resample(const Buf& in, double ratio) // ratio = inRate/outRate
{
    const int n = (int) (in.getNumSamples() / ratio);
    Buf out(in.getNumChannels(), n);
    for (int c = 0; c < in.getNumChannels(); ++c)
    {
        juce::WindowedSincInterpolator it;
        it.process(ratio, in.getReadPointer(c), out.getWritePointer(c), n);
    }
    return out;
}

void writeWav(const Buf& b, double sr, const juce::File& f)
{
    f.deleteFile();
    juce::WavAudioFormat wavFmt;
    std::unique_ptr<juce::FileOutputStream> os(f.createOutputStream());
    if (os == nullptr) return;
    std::unique_ptr<juce::AudioFormatWriter> w(wavFmt.createWriterFor(os.get(), sr, (unsigned) b.getNumChannels(), 24, {}, 0));
    if (w != nullptr) { os.release(); w->writeFromAudioSampleBuffer(b, 0, b.getNumSamples()); }
}

double rms(const Buf& b) { return b.getRMSLevel(0, 0, b.getNumSamples()); }

// Best-lag normalised match; returns residual dB (higher = more similar).
double compare(const Buf& a, const Buf& b, int& lagOut)
{
    const int n = std::min(a.getNumSamples(), b.getNumSamples());
    const int skip = n / 4, len = n / 2;
    double best = -1e9; int bestLag = 0;
    const float* x = a.getReadPointer(0);
    const float* y = b.getReadPointer(0);
    for (int lag = -9000; lag <= 9000; ++lag)
    {
        double xy = 0, yy = 0;
        for (int i = skip; i < skip + len; i += 3)
        {
            const int j = i + lag;
            if (j < 0 || j >= n) continue;
            xy += x[i] * y[j]; yy += y[j] * y[j];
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
        xx += x[i] * x[i]; xy += x[i] * y[j]; yy += y[j] * y[j];
    }
    const double g = yy > 0 ? xy / yy : 0;
    double res = 0;
    for (int i = skip; i < skip + len; ++i)
    {
        const int j = i + bestLag;
        if (j < 0 || j >= n) continue;
        const double d = x[i] - g * y[j]; res += d * d;
    }
    return 10 * std::log10((xx + 1e-20) / (res + 1e-20));
}

// Runs the plugin through the host wrapper at hostRate/hostBlock and returns
// the output resampled to refRate for comparison.
Buf runHost(host::plugin::PluginLoader& loader, const host::plugin::PluginInfo& info,
            const Buf& sig48, double hostRate, int hostBlock, double refRate)
{
    auto inst = loader.load(info);
    if (! inst) { std::cerr << "load failed\n"; return {}; }
    inst->prepare(hostRate, hostBlock);
    Buf in = hostRate == refRate ? sig48 : resample(sig48, refRate / hostRate);
    if (hostRate > refRate && juce::SystemStats::getEnvironmentVariable("PROBE_HF", "0") == "1")
        for (int c = 0; c < 2; ++c) // 30 kHz tone: only exists at the high host rate, must not alias into the audible band
            for (int i = 0; i < in.getNumSamples(); ++i)
                in.getWritePointer(c)[i] += 0.05f * (float) std::sin(2.0 * juce::MathConstants<double>::pi * 30000.0 * i / hostRate);
    Buf out(2, in.getNumSamples());
    out.clear();
    for (int pos = 0; pos + hostBlock <= in.getNumSamples(); pos += hostBlock)
    {
        float* ip[2] = { in.getWritePointer(0) + pos, in.getWritePointer(1) + pos };
        float* op[2] = { out.getWritePointer(0) + pos, out.getWritePointer(1) + pos };
        inst->process(ip, 2, op, 2, hostBlock);
        juce::Thread::sleep((int) (1000.0 * hostBlock / hostRate)); // pace like a device callback
    }
    juce::Thread::sleep(500);
    return hostRate == refRate ? out : resample(out, hostRate / refRate);
}

// Dumps everything a host can learn about a plugin: formats, buses, supported
// layouts, MIDI, latency, parameters (with defaults) and state size.
void inspectPlugin(host::plugin::PluginLoader& loader, const host::plugin::PluginInfo& info)
{
    juce::PluginDescription desc;
    loader.describePlugin(info, desc);
    juce::String err;
    std::unique_ptr<juce::AudioPluginInstance> p(
        loader.formatManager().createPluginInstance(desc, 48000.0, 480, err));
    if (p == nullptr) { std::cout << "inspect: load failed: " << err << "\n"; return; }

    std::cout << "=== " << desc.name << " | " << desc.pluginFormatName << " | " << desc.manufacturerName
              << " | v" << desc.version << " | uid " << desc.uniqueId << " ===\n";
    std::cout << "file: " << desc.fileOrIdentifier << "\n";
    std::cout << "acceptsMidi " << p->acceptsMidi() << " producesMidi " << p->producesMidi() << " isMidiEffect " << p->isMidiEffect()
              << " hasEditor " << p->hasEditor() << " supportsDouble " << p->supportsDoublePrecisionProcessing()
              << " tail " << p->getTailLengthSeconds() << "s latency(before prepare) " << p->getLatencySamples()
              << " programs " << p->getNumPrograms() << " isInstrument " << desc.isInstrument << "\n";
    for (int dir = 0; dir < 2; ++dir)
    {
        const bool isIn = dir == 0;
        for (int b = 0; b < p->getBusCount(isIn); ++b)
        {
            auto* bus = p->getBus(isIn, b);
            std::cout << (isIn ? "in" : "out") << " bus " << b << " '" << bus->getName() << "' enabled " << bus->isEnabled()
                      << " default " << bus->getDefaultLayout().getDescription()
                      << " current " << bus->getCurrentLayout().getDescription() << "\n";
        }
    }
    for (auto layoutIn : { juce::AudioChannelSet::mono(), juce::AudioChannelSet::stereo() })
        for (auto layoutOut : { juce::AudioChannelSet::mono(), juce::AudioChannelSet::stereo() })
        {
            auto l = p->getBusesLayout();
            if (! l.inputBuses.isEmpty()) l.inputBuses.getReference(0) = layoutIn;
            if (! l.outputBuses.isEmpty()) l.outputBuses.getReference(0) = layoutOut;
            std::cout << "layout " << layoutIn.getDescription() << " -> " << layoutOut.getDescription()
                      << " supported: " << p->checkBusesLayoutSupported(l) << "\n";
        }

    p->setRateAndBufferSizeDetails(48000.0, 480);
    p->prepareToPlay(48000.0, 480);
    std::cout << "latency(after prepare) " << p->getLatencySamples() << "\n";
    std::cout << "parameters " << p->getParameters().size() << ":\n";
    for (auto* prm : p->getParameters())
        std::cout << "  [" << prm->getParameterIndex() << "] '" << prm->getName(64) << "' = " << prm->getValue()
                  << " (" << prm->getText(prm->getValue(), 32) << ") default " << prm->getDefaultValue()
                  << (prm->isAutomatable() ? "" : " [not automatable]") << (prm->isMetaParameter() ? " [meta]" : "") << "\n";
    juce::MemoryBlock st; p->getStateInformation(st);
    std::cout << "state size " << st.getSize() << " bytes\n";
    p->releaseResources();
}

// Renders the signal through Clear with different stem settings and prints how
// much each stem contributes (band energy relative to the input).
void stemExperiment(host::plugin::PluginLoader& loader, const host::plugin::PluginInfo& info, const Buf& sig, double rate)
{
    struct Variant { const char* name; double ambDb; bool ambMute; bool reverbMute; bool voiceMute; };
    const Variant variants[] = {
        { "default (all 0 dB)",              0,   false, false, false },
        { "ambience -10 dB",                 -10, false, false, false },
        { "reverb muted",                    0,   false, true,  false },
        { "OBS preset (amb -10, reverb off)", -10, false, true,  false },
        { "ambience muted + reverb off",     0,   true,  true,  false },
        { "voice muted (ambience+reverb only)", 0, false, false, true },
    };
    auto bandsOf = [&](const Buf& b)
    {
        const int n = juce::jmin(b.getNumSamples(), 1 << 18);
        std::vector<double> mag(n / 2 + 1, 0.0);
        juce::dsp::FFT fft(18);
        std::vector<float> data(2u << 18, 0.0f);
        for (int i = 0; i < n; ++i) data[i] = b.getSample(0, i) * (0.5f - 0.5f * std::cos(2.0f * 3.14159265f * i / n));
        fft.performFrequencyOnlyForwardTransform(data.data());
        const double binHz = rate / (1 << 18);
        std::array<double, 5> e {};
        const double edges[] = { 0, 300, 1000, 3000, 8000, 24000 };
        for (int i = 0; i < (1 << 17); ++i)
            for (int k = 0; k < 5; ++k)
                if (i * binHz >= edges[k] && i * binHz < edges[k + 1]) e[k] += (double) data[i] * data[i];
        return e;
    };
    const auto inBands = bandsOf(sig);
    std::cout << "stem experiment (energy per band 0-300/300-1k/1-3k/3-8k/8-24k Hz in dB re input; rms)\n";
    for (auto& v : variants)
    {
        juce::PluginDescription desc; loader.describePlugin(info, desc);
        juce::String err;
        std::unique_ptr<juce::AudioPluginInstance> p(loader.formatManager().createPluginInstance(desc, rate, 480, err));
        if (! p) return;
        p->setPlayConfigDetails(2, 2, rate, 480);
        p->prepareToPlay(rate, 480);
        auto& prm = p->getParameters();
        auto setDb = [&](int idx, double db)
        {
            // search normalised value whose text parses to the requested dB
            double best = 0.5, bestErr = 1e9;
            for (int i = 0; i <= 1000; ++i)
            {
                const float nv = i / 1000.0f;
                const double t = prm[idx]->getText(nv, 16).getDoubleValue();
                if (std::abs(t - db) < bestErr) { bestErr = std::abs(t - db); best = nv; }
            }
            prm[idx]->setValue((float) best);
        };
        if (v.ambDb != 0) setDb(0, v.ambDb);
        if (v.ambMute) prm[2]->setValue(1.0f);
        if (v.voiceMute) prm[6]->setValue(1.0f);
        if (v.reverbMute) prm[10]->setValue(1.0f);
        Buf out(2, sig.getNumSamples()); out.clear();
        Buf work(2, 480); juce::MidiBuffer midi;
        for (int pos = 0; pos + 480 <= sig.getNumSamples(); pos += 480)
        {
            for (int c = 0; c < 2; ++c) work.copyFrom(c, 0, sig, c, pos, 480);
            p->processBlock(work, midi);
            for (int c = 0; c < 2; ++c) out.copyFrom(c, pos, work, c, 0, 480);
        }
        const auto b = bandsOf(out);
        std::cout << "  " << v.name << ":  ";
        for (int k = 0; k < 5; ++k) std::cout << juce::String(10 * std::log10((b[k] + 1e-20) / (inBands[k] + 1e-20)), 1) << "  ";
        std::cout << " rms " << juce::String(out.getRMSLevel(0, 0, out.getNumSamples()), 4) << "\n";
        writeWav(out, rate, juce::File::getCurrentWorkingDirectory().getChildFile("stem_" + juce::String(&v - variants) + ".wav"));
    }
}

// Measures how long a host spends on a plugin's lifecycle calls.
void timingProbe(host::plugin::PluginLoader& loader, const host::plugin::PluginInfo& info)
{
    auto ms = [] { return juce::Time::getMillisecondCounterHiRes(); };
    juce::PluginDescription desc;
    const double t0 = ms();
    loader.describePlugin(info, desc);
    const double t1 = ms();
    juce::String err;
    std::unique_ptr<juce::AudioPluginInstance> p(loader.formatManager().createPluginInstance(desc, 48000.0, 480, err));
    const double t2 = ms();
    std::cout << "describePlugin (scan file): " << t1 - t0 << " ms\ncreatePluginInstance: " << t2 - t1 << " ms\n";
    if (! p) return;
    for (int i = 0; i < 4; ++i)
    {
        const double a = ms();
        p->setRateAndBufferSizeDetails(i % 2 ? 48000.0 : 96000.0, 480);
        p->prepareToPlay(i % 2 ? 48000.0 : 96000.0, 480);
        std::cout << "prepareToPlay #" << i << " (" << (i % 2 ? 48000 : 96000) << " Hz): " << ms() - a << " ms\n";
    }
    const double c = ms();
    juce::MemoryBlock st; p->getStateInformation(st);
    std::cout << "getState: " << ms() - c << " ms\n";
    const double d = ms();
    std::unique_ptr<juce::AudioProcessorEditor> ed(p->createEditorIfNeeded());
    std::cout << "createEditor: " << ms() - d << " ms  (" << (ed ? "ok" : "none") << ")\n";
    const double e = ms();
    ed.reset();
    std::cout << "destroy editor: " << ms() - e << " ms\n";
}

// Opens the plugin editor inside a real window (this is what triggers the
// plugin's editor-open callbacks) and runs the message loop briefly.
void editorProbe(host::plugin::PluginLoader& loader, const host::plugin::PluginInfo& info)
{
    juce::PluginDescription desc;
    loader.describePlugin(info, desc);
    juce::String err;
    std::unique_ptr<juce::AudioPluginInstance> p(loader.formatManager().createPluginInstance(desc, 48000.0, 480, err));
    if (! p) { std::cout << "load failed: " << err << "\n"; return; }
    p->setRateAndBufferSizeDetails(48000.0, 480);
    p->prepareToPlay(48000.0, 480);

    struct Win : juce::DocumentWindow
    {
        Win() : juce::DocumentWindow("probe", juce::Colours::black, juce::DocumentWindow::allButtons) {}
        void closeButtonPressed() override {}
    } win;
    std::cout << "creating editor...\n" << std::flush;
    auto* editor = p->createEditorIfNeeded();
    std::cout << "editor " << (editor ? "created" : "null") << ", attaching to window...\n" << std::flush;
    win.setContentOwned(editor, true);
    win.setVisible(true);
    std::cout << "window shown, running message loop...\n" << std::flush;
    const auto end = juce::Time::getMillisecondCounter() + 2500;
    while (juce::Time::getMillisecondCounter() < end)
        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
    std::cout << "editor open OK (no crash)\n";
    win.clearContentComponent();
}

// Feeds a clearly stereo signal (different tones left/right) through the plugin
// and reports whether the output is still stereo. A saved plugin state can be
// applied first (PROBE_STATE_B64 = base64 of the state blob).
void stereoProbe(host::plugin::PluginLoader& loader, const host::plugin::PluginInfo& info)
{
    juce::PluginDescription desc;
    loader.describePlugin(info, desc);
    juce::String err;
    std::unique_ptr<juce::AudioPluginInstance> p(loader.formatManager().createPluginInstance(desc, 48000.0, 480, err));
    if (! p) { std::cout << "load failed: " << err << "\n"; return; }

    const auto b64 = juce::SystemStats::getEnvironmentVariable("PROBE_STATE_B64", {});
    if (b64.isNotEmpty())
    {
        juce::MemoryBlock state;
        state.fromBase64Encoding(b64);
        p->setStateInformation(state.getData(), (int) state.getSize());
        std::cout << "applied saved state (" << state.getSize() << " bytes)\n";
    }
    for (auto* prm : p->getParameters())
        if (prm->getName(64).containsIgnoreCase("mono") || prm->getName(64).containsIgnoreCase("stereo"))
            std::cout << "param '" << prm->getName(64) << "' = " << prm->getText(prm->getValue(), 16) << "\n";

    p->setRateAndBufferSizeDetails(48000.0, 480);
    p->prepareToPlay(48000.0, 480);

    const int total = 48000 * 4;
    Buf in(2, total);
    for (int i = 0; i < total; ++i)
    {
        in.setSample(0, i, 0.3f * (float) std::sin(2 * juce::MathConstants<double>::pi * 220.0 * i / 48000.0));
        in.setSample(1, i, 0.3f * (float) std::sin(2 * juce::MathConstants<double>::pi * 330.0 * i / 48000.0));
    }
    Buf out(2, total); out.clear();
    Buf work(2, 480); juce::MidiBuffer midi;
    for (int pos = 0; pos + 480 <= total; pos += 480)
    {
        for (int c = 0; c < 2; ++c) work.copyFrom(c, 0, in, c, pos, 480);
        p->processBlock(work, midi);
        for (int c = 0; c < 2; ++c) out.copyFrom(c, pos, work, c, 0, 480);
    }
    double ll = 0, rr = 0, lr = 0, dd = 0;
    for (int i = total / 2; i < total; ++i)
    {
        const double l = out.getSample(0, i), r = out.getSample(1, i);
        ll += l * l; rr += r * r; lr += l * r; dd += (l - r) * (l - r);
    }
    std::cout << "output rms L " << std::sqrt(ll / (total / 2)) << "  R " << std::sqrt(rr / (total / 2))
              << "  L/R correlation " << lr / std::sqrt(ll * rr + 1e-30)
              << "  RMS(L-R) " << std::sqrt(dd / (total / 2)) << "  => " << (dd / (total / 2) < 1e-8 ? "MONO (L == R)" : "stereo") << "\n";
}

// Independent LightHost-style reference: raw JUCE AudioPluginInstance, no host
// wrapper at all. Returns the processed signal (same length as input).
Buf runRaw(host::plugin::PluginLoader& loader, const host::plugin::PluginInfo& info,
           const Buf& sig, double rate, int block, bool setPlayHead)
{
    juce::PluginDescription desc;
    loader.describePlugin(info, desc);
    juce::String err;
    std::unique_ptr<juce::AudioPluginInstance> p(loader.formatManager().createPluginInstance(desc, rate, block, err));
    if (p == nullptr) return {};
    p->setPlayConfigDetails(2, 2, rate, block);
    p->setRateAndBufferSizeDetails(rate, block);
    p->prepareToPlay(rate, block);

    struct Head : juce::AudioPlayHead
    {
        juce::Optional<PositionInfo> getPosition() const override
        {
            PositionInfo i; i.setIsPlaying(true); i.setBpm(120); i.setTimeInSamples(pos); return i;
        }
        mutable juce::int64 pos = 0;
    } head;
    if (setPlayHead) p->setPlayHead(&head);

    Buf out(2, sig.getNumSamples()); out.clear();
    Buf work(2, block);
    juce::MidiBuffer midi;
    for (int pos = 0; pos + block <= sig.getNumSamples(); pos += block)
    {
        for (int c = 0; c < 2; ++c) work.copyFrom(c, 0, sig, c, pos, block);
        head.pos = pos;
        p->processBlock(work, midi);
        for (int c = 0; c < 2; ++c) out.copyFrom(c, pos, work, c, 0, block);
    }
    p->releaseResources();
    return out;
}
}

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    const juce::String pluginPath = argc > 1 ? argv[1] : "C:/Program Files/Common Files/VST3/Clear.vst3";
    const juce::File wav = argc > 2 ? juce::File(argv[2]) : juce::File();
    const juce::File outDir = juce::File::getCurrentWorkingDirectory();

    host::plugin::PluginLoader loader;
    host::plugin::PluginInfo info;
    info.path = pluginPath.toStdString();
    info.name = juce::File(pluginPath).getFileNameWithoutExtension().toStdString();
    info.format = pluginPath.endsWithIgnoreCase(".dll") ? host::plugin::PluginFormat::VST2 : host::plugin::PluginFormat::VST3;

    if (juce::SystemStats::getEnvironmentVariable("PROBE_MODE", "") == "stems")
    {
        stemExperiment(loader, info, makeSignal(48000.0, 8.0, wav), 48000.0);
        return 0;
    }
    if (juce::SystemStats::getEnvironmentVariable("PROBE_MODE", "") == "stereo")
    {
        stereoProbe(loader, info);
        return 0;
    }
    if (juce::SystemStats::getEnvironmentVariable("PROBE_MODE", "") == "editor")
    {
        editorProbe(loader, info);
        return 0;
    }
    if (juce::SystemStats::getEnvironmentVariable("PROBE_MODE", "") == "timing")
    {
        timingProbe(loader, info);
        return 0;
    }
    if (juce::SystemStats::getEnvironmentVariable("PROBE_MODE", "") == "inspect")
    {
        inspectPlugin(loader, info);
        return 0;
    }

    const double ref = 48000.0;
    Buf sig = makeSignal(ref, 8.0, wav);
    if (juce::SystemStats::getEnvironmentVariable("PROBE_R_SILENT", "0") == "1")
        sig.clear(1, 0, sig.getNumSamples());
    writeWav(sig, ref, outDir.getChildFile("probe_input.wav"));
    std::cout << "input rms " << rms(sig) << " samples " << sig.getNumSamples() << "\n";

    // Reference: plugin driven directly at 48k with 480-sample blocks (OBS-like).
    Buf refOut;
    {
        auto inst = loader.load(info);
        if (! inst) { std::cerr << "load failed\n"; return 1; }
        inst->prepare(ref, 480);
        double worstMs = 0, totalMs = 0; int blocks = 0, over = 0, overLate = 0;
        Buf in = sig; refOut.setSize(2, in.getNumSamples()); refOut.clear();
        for (int pos = 0; pos + 480 <= in.getNumSamples(); pos += 480)
        {
            float* ip[2] = { in.getWritePointer(0) + pos, in.getWritePointer(1) + pos };
            float* op[2] = { refOut.getWritePointer(0) + pos, refOut.getWritePointer(1) + pos };
            const auto t0 = juce::Time::getMillisecondCounterHiRes();
            inst->process(ip, 2, op, 2, 480);
            const double ms = juce::Time::getMillisecondCounterHiRes() - t0;
            juce::Thread::sleep(10);
            worstMs = std::max(worstMs, ms); totalMs += ms; ++blocks; if (ms > 10.0) { ++over; if (blocks > 100) ++overLate; }
        }
        std::cout << "Clear 480-sample block (10 ms budget): avg " << totalMs / blocks << " ms, worst " << worstMs << " ms, blocks>10ms: " << over << "/" << blocks << " (after first 100: " << overLate << ")\n";
    }
    writeWav(refOut, ref, outDir.getChildFile("probe_ref48k.wav"));
    {
        int lag0 = 0;
        std::cout << "ref48k rmsL " << refOut.getRMSLevel(0, 0, refOut.getNumSamples())
                  << " rmsR " << refOut.getRMSLevel(1, 0, refOut.getNumSamples())
                  << "  match-vs-input(L) " << compare(sig, refOut, lag0) << " dB\n";
    }

    {
        // Independent LightHost-style references (no wrapper) vs the wrapper reference.
        for (bool playHead : { false, true })
        {
            Buf raw = runRaw(loader, info, sig, ref, 480, playHead);
            if (raw.getNumSamples() == 0) continue;
            int lag = 0;
            const double db = compare(raw, refOut, lag);
            std::cout << "RAW JUCE (playhead " << playHead << ") vs wrapper@48k/480: match " << db << " dB lag " << lag
                      << "  rmsL " << raw.getRMSLevel(0, 0, raw.getNumSamples()) << " rmsR " << raw.getRMSLevel(1, 0, raw.getNumSamples()) << "\n";
            writeWav(raw, ref, outDir.getChildFile(playHead ? "probe_raw_playhead.wav" : "probe_raw.wav"));
        }
    }

    struct Case { double rate; int block; };
    for (auto c : { Case{ 48000, 480 }, Case{ 48000, 960 }, Case{ 96000, 960 }, Case{ 96000, 480 }, Case{ 44100, 441 } })
    {
        Buf o = runHost(loader, info, sig, c.rate, c.block, ref);
        if (o.getNumSamples() == 0) continue;
        int lag = 0;
        const double db = compare(refOut, o, lag);
        std::cout << "host " << c.rate << "Hz/" << c.block << ": rms " << rms(o)
                  << "  match-vs-ref " << db << " dB  lag " << lag << "\n";
        writeWav(o, ref, outDir.getChildFile("probe_host_" + juce::String((int) c.rate) + "_" + juce::String(c.block) + ".wav"));
    }
    return 0;
}
