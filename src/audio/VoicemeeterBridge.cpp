#include "audio/VoicemeeterBridge.h"

#include "audio/DeviceEngine.h"

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace host::audio
{
namespace
{
    // Binary layout of the Voicemeeter Remote API audio callback (documented in
    // the Voicemeeter SDK, VoicemeeterRemote.h). Only the parts used here.
    struct VmAudioInfo
    {
        long samplerate;
        long nbSamplePerFrame;
    };

    struct VmAudioBuffer
    {
        long audiobuffer_sr;
        long audiobuffer_nbs;
        long audiobuffer_nbi;
        long audiobuffer_nbo;
        float* audiobuffer_r[128];
        float* audiobuffer_w[128];
    };

    constexpr long kCmdStarting = 1;
    constexpr long kCmdEnding = 2;
    constexpr long kCmdChange = 3;
    constexpr long kCmdBufferIn = 10;
    constexpr long kModeInput = 0x00000001;

    using CallbackFn = long(__stdcall*)(void*, long, void*, long);
    using LoginFn = long(__stdcall*)();
    using LogoutFn = long(__stdcall*)();
    using RegisterFn = long(__stdcall*)(long, CallbackFn, void*, char*);
    using StartFn = long(__stdcall*)();
    using StopFn = long(__stdcall*)();
    using UnregisterFn = long(__stdcall*)();

    juce::File findDll()
    {
        const auto uninstall = juce::WindowsRegistry::getValue(
            "HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
            "VB:Voicemeeter {17359A74-1236-5467}\\UninstallString");

        if (uninstall.isNotEmpty())
        {
            const auto dir = juce::File(uninstall.unquoted()).getParentDirectory();
            const auto dll = dir.getChildFile("VoicemeeterRemote64.dll");
            if (dll.existsAsFile())
                return dll;
        }

        const auto fallback = juce::File("C:\\Program Files (x86)\\VB\\Voicemeeter\\VoicemeeterRemote64.dll");
        return fallback.existsAsFile() ? fallback : juce::File();
    }
}

struct VoicemeeterBridge::Api
{
    HMODULE module = nullptr;
    LoginFn login = nullptr;
    LogoutFn logout = nullptr;
    RegisterFn registerCallback = nullptr;
    StartFn start = nullptr;
    StopFn stop = nullptr;
    UnregisterFn unregister = nullptr;
    bool loggedIn = false;
    bool registered = false;
    bool started = false;

    ~Api()
    {
        if (started && stop != nullptr)
            stop();
        if (registered && unregister != nullptr)
            unregister();
        if (loggedIn && logout != nullptr)
            logout();
        if (module != nullptr)
            FreeLibrary(module);
    }
};

VoicemeeterBridge::VoicemeeterBridge() = default;

VoicemeeterBridge::~VoicemeeterBridge()
{
    alive_->store(false);
    stop();
}

bool VoicemeeterBridge::isInstalled()
{
    return findDll().existsAsFile();
}

juce::String VoicemeeterBridge::start(const std::vector<Lane>& lanes)
{
    if (running_.load())
        return {};
    if (lanes.empty())
        return "No Voicemeeter strip selected.";

    const auto dllFile = findDll();
    if (! dllFile.existsAsFile())
        return "Voicemeeter Remote API (VoicemeeterRemote64.dll) not found - is Voicemeeter installed?";

    auto api = std::make_unique<Api>();
    api->module = LoadLibraryW(dllFile.getFullPathName().toWideCharPointer());
    if (api->module == nullptr)
        return "Could not load " + dllFile.getFullPathName();

    const auto load = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(api->module, name)); };
    api->login = reinterpret_cast<LoginFn>(load("VBVMR_Login"));
    api->logout = reinterpret_cast<LogoutFn>(load("VBVMR_Logout"));
    api->registerCallback = reinterpret_cast<RegisterFn>(load("VBVMR_AudioCallbackRegister"));
    api->start = reinterpret_cast<StartFn>(load("VBVMR_AudioCallbackStart"));
    api->stop = reinterpret_cast<StopFn>(load("VBVMR_AudioCallbackStop"));
    api->unregister = reinterpret_cast<UnregisterFn>(load("VBVMR_AudioCallbackUnregister"));
    if (api->login == nullptr || api->registerCallback == nullptr || api->start == nullptr || api->unregister == nullptr)
        return "The Voicemeeter Remote API DLL does not export the audio callback functions.";

    const auto loginResult = api->login();
    if (loginResult < 0)
        return "Voicemeeter login failed (code " + juce::String(static_cast<int>(loginResult)) + ").";
    api->loggedIn = true;
    if (loginResult == 1)
        return "Voicemeeter is not running. Start Voicemeeter first.";

    lanes_.clear();
    for (const auto& lane : lanes)
    {
        if (lane.engine == nullptr)
            continue;
        auto state = std::make_unique<LaneState>();
        state->lane = lane;
        state->scratch.assign(static_cast<size_t>(kMaxFrame) * 2, 0.0f);
        lanes_.push_back(std::move(state));
    }
    if (lanes_.empty())
        return "No Voicemeeter strip selected.";

    ready_.store(false);
    formatRate_.store(0.0);
    formatFrame_.store(0);

    char clientName[64] = {};
    std::strncpy(clientName, "VST Host", sizeof(clientName) - 1);
    const auto registerResult = api->registerCallback(kModeInput, &VoicemeeterBridge::callbackThunk, this, clientName);
    if (registerResult == 1)
        return "Another application (" + juce::String(clientName) + ") already uses the Voicemeeter input callback.";
    if (registerResult != 0)
        return "Could not register the Voicemeeter audio callback (code " + juce::String(static_cast<int>(registerResult)) + ").";
    api->registered = true;

    running_.store(true);
    if (api->start() != 0)
    {
        running_.store(false);
        return "Could not start the Voicemeeter audio callback.";
    }
    api->started = true;

    api_ = std::move(api);
    return {};
}

void VoicemeeterBridge::stop()
{
    ready_.store(false);
    running_.store(false);
    api_.reset(); // stops, unregisters, logs out and unloads the DLL (no more callbacks)
    for (auto& lane : lanes_)
        stopWorker(*lane);
}

std::vector<float> VoicemeeterBridge::takeChannelPeaks()
{
    std::vector<float> peaks(static_cast<size_t>(std::clamp(channelCount_.load(), 0, 128)));
    for (size_t i = 0; i < peaks.size(); ++i)
        peaks[i] = channelPeaks_[i].exchange(0.0f);
    return peaks;
}

VoicemeeterBridge::Stats VoicemeeterBridge::takeStats(size_t laneIndex) noexcept
{
    Stats result;
    if (laneIndex >= lanes_.size())
        return result;
    auto& lane = *lanes_[laneIndex];
    result.processed = lane.processed.exchange(0);
    result.passedThrough = lane.passedThrough.exchange(0);
    result.peakIn = lane.peakIn.exchange(0.0f);
    result.peakOut = lane.peakOut.exchange(0.0f);
    const auto sum = lane.sumUs.exchange(0);
    result.avgUs = result.processed > 0 ? static_cast<double>(sum) / result.processed : 0.0;
    result.maxUs = lane.maxUs.exchange(0);
    result.overBudget = lane.overBudget.exchange(0);
    result.underruns = lane.underruns.exchange(0);
    return result;
}

void VoicemeeterBridge::setReady(double sampleRate, int frameSize) noexcept
{
    ready_.store(false);
    if (bufferFrames_ > 0)
        for (auto& lane : lanes_)
            startWorker(*lane, frameSize, sampleRate);

    readyRate_.store(sampleRate);
    readyFrame_.store(frameSize);
    ready_.store(true);
}

void VoicemeeterBridge::stopWorker(LaneState& lane)
{
    if (lane.worker != nullptr)
    {
        lane.worker->signalThreadShouldExit();
        lane.wake.signal();
        lane.worker->stopThread(2000);
        lane.worker.reset();
    }
}

void VoicemeeterBridge::startWorker(LaneState& lane, int frames, double rate)
{
    stopWorker(lane);

    const int capacity = bufferFrames_ + 4;
    lane.slotFrames = frames;
    const auto slotFloats = static_cast<size_t>(frames) * 2;
    lane.inSlots.assign(slotFloats * static_cast<size_t>(capacity), 0.0f);
    lane.outSlots.assign(slotFloats * static_cast<size_t>(capacity), 0.0f);
    lane.inFifo.setTotalSize(capacity);
    lane.outFifo.setTotalSize(capacity);
    lane.inFifo.reset();
    lane.outFifo.reset();

    // Pre-fill the output with silence: this is the buffering (latency) that lets
    // the worker run a few frames behind the callback.
    int s1 = 0, n1 = 0, s2 = 0, n2 = 0;
    lane.outFifo.prepareToWrite(bufferFrames_, s1, n1, s2, n2);
    lane.outFifo.finishedWrite(n1 + n2);

    struct LaneThread final : juce::Thread
    {
        LaneThread(VoicemeeterBridge& o, LaneState& l, double r) : juce::Thread("VoicemeeterLane"), owner(o), lane(l), rate(r) {}
        void run() override { owner.workerLoop(lane, rate); }
        VoicemeeterBridge& owner;
        LaneState& lane;
        double rate;
    };
    lane.worker = std::make_unique<LaneThread>(*this, lane, rate);
    lane.worker->startThread(juce::Thread::Priority::highest);
}

void VoicemeeterBridge::processFrame(LaneState& lane, const float* inL, const float* inR, float* outL, float* outR,
                                     int frames, double rate)
{
    const float* in[2] = { inL, inR };
    float* out[2] = { outL, outR };
    const juce::AudioIODeviceCallbackContext context {};

    const auto t0 = juce::Time::getHighResolutionTicks();
    lane.lane.engine->audioDeviceIOCallbackWithContext(in, 2, out, 2, frames, context);
    const auto us = static_cast<unsigned>(juce::Time::highResolutionTicksToSeconds(
                        juce::Time::getHighResolutionTicks() - t0) * 1.0e6);
    lane.sumUs.fetch_add(us, std::memory_order_relaxed);
    if (us > lane.maxUs.load(std::memory_order_relaxed))
        lane.maxUs.store(us, std::memory_order_relaxed);
    if (static_cast<double>(us) > 1.0e6 * frames / std::max(1.0, rate))
        lane.overBudget.fetch_add(1, std::memory_order_relaxed);

    float pin = 0.0f, pout = 0.0f;
    for (int i = 0; i < frames; ++i)
    {
        pin = std::max({ pin, std::abs(inL[i]), std::abs(inR[i]) });
        pout = std::max({ pout, std::abs(outL[i]), std::abs(outR[i]) });
    }
    if (pin > lane.peakIn.load(std::memory_order_relaxed)) lane.peakIn.store(pin, std::memory_order_relaxed);
    if (pout > lane.peakOut.load(std::memory_order_relaxed)) lane.peakOut.store(pout, std::memory_order_relaxed);
    lane.processed.fetch_add(1, std::memory_order_relaxed);
}

void VoicemeeterBridge::workerLoop(LaneState& lane, double rate)
{
    const int frames = lane.slotFrames;
    const size_t slotFloats = static_cast<size_t>(frames) * 2;
    std::vector<float> out(slotFloats, 0.0f);

    while (! juce::Thread::currentThreadShouldExit())
    {
        int i1 = 0, in1 = 0, i2 = 0, in2 = 0;
        lane.inFifo.prepareToRead(1, i1, in1, i2, in2);
        if (in1 == 0)
        {
            lane.wake.wait(20);
            continue;
        }

        const float* inL = lane.inSlots.data() + static_cast<size_t>(i1) * slotFloats;
        processFrame(lane, inL, inL + frames, out.data(), out.data() + frames, frames, rate);
        lane.inFifo.finishedRead(1);

        // The callback drains one output frame per frame it pushes; wait for room.
        int o1 = 0, on1 = 0, o2 = 0, on2 = 0;
        lane.outFifo.prepareToWrite(1, o1, on1, o2, on2);
        while (on1 == 0 && ! juce::Thread::currentThreadShouldExit())
        {
            juce::Thread::sleep(1);
            lane.outFifo.prepareToWrite(1, o1, on1, o2, on2);
        }
        if (on1 == 0)
            break;
        std::memcpy(lane.outSlots.data() + static_cast<size_t>(o1) * slotFloats, out.data(), slotFloats * sizeof(float));
        lane.outFifo.finishedWrite(1);
    }
}

long __stdcall VoicemeeterBridge::callbackThunk(void* user, long command, void* data, long extra)
{
    (void) extra;
    return static_cast<VoicemeeterBridge*>(user)->handleCallback(command, data);
}

void VoicemeeterBridge::postFormat(double rate, int frame)
{
    // Reconfiguring the engine prepares plug-ins, which needs the message thread.
    auto alive = alive_;
    juce::MessageManager::callAsync([this, alive, rate, frame]
    {
        if (alive->load() && running_.load() && onFormat)
            onFormat(rate, frame);
    });
}

long VoicemeeterBridge::handleCallback(long command, void* data)
{
    switch (command)
    {
        case kCmdStarting:
        case kCmdChange:
        {
            ready_.store(false);
            if (data != nullptr)
            {
                const auto* info = static_cast<const VmAudioInfo*>(data);
                formatRate_.store(static_cast<double>(info->samplerate));
                formatFrame_.store(static_cast<int>(info->nbSamplePerFrame));
                postFormat(static_cast<double>(info->samplerate), static_cast<int>(info->nbSamplePerFrame));
            }
            return 0;
        }

        case kCmdEnding:
            ready_.store(false);
            return 0;

        case kCmdBufferIn:
        {
            auto* buffer = static_cast<VmAudioBuffer*>(data);
            if (buffer == nullptr)
                return 0;

            const int frames = static_cast<int>(buffer->audiobuffer_nbs);
            const int inputs = std::min<int>(static_cast<int>(buffer->audiobuffer_nbi), 128);
            const int outputs = std::min<int>(static_cast<int>(buffer->audiobuffer_nbo), 128);

            if (channelDiagnostics_.load(std::memory_order_relaxed))
            {
                channelCount_.store(inputs);
                for (int ch = 0; ch < inputs; ++ch)
                {
                    if (buffer->audiobuffer_r[ch] == nullptr)
                        continue;
                    float peak = 0.0f;
                    for (int i = 0; i < frames; ++i)
                        peak = std::max(peak, std::abs(buffer->audiobuffer_r[ch][i]));
                    if (peak > channelPeaks_[ch].load(std::memory_order_relaxed))
                        channelPeaks_[ch].store(peak, std::memory_order_relaxed);
                }
            }

            // Everything passes through unchanged except the selected strip.
            for (int ch = 0; ch < std::min(inputs, outputs); ++ch)
                if (buffer->audiobuffer_r[ch] != nullptr && buffer->audiobuffer_w[ch] != nullptr
                    && buffer->audiobuffer_r[ch] != buffer->audiobuffer_w[ch])
                    std::memcpy(buffer->audiobuffer_w[ch], buffer->audiobuffer_r[ch], static_cast<size_t>(frames) * sizeof(float));

            const bool formatOk = ready_.load(std::memory_order_acquire) && frames > 0 && frames <= kMaxFrame
                                  && static_cast<double>(buffer->audiobuffer_sr) == readyRate_.load()
                                  && frames == readyFrame_.load();

            for (auto& laneState : lanes_)
            {
                const int left = laneState->lane.strip * 2;
                const int right = left + 1;
                if (! formatOk || right >= inputs || right >= outputs
                    || buffer->audiobuffer_r[left] == nullptr || buffer->audiobuffer_r[right] == nullptr
                    || buffer->audiobuffer_w[left] == nullptr || buffer->audiobuffer_w[right] == nullptr)
                {
                    laneState->passedThrough.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }

                if (bufferFrames_ > 0 && laneState->worker != nullptr && laneState->slotFrames == frames)
                {
                    // Buffered mode: only copy audio in and out; the lane's worker
                    // thread does the processing a few frames behind.
                    const size_t slotFloats = static_cast<size_t>(frames) * 2;
                    int w1 = 0, wn1 = 0, w2 = 0, wn2 = 0;
                    laneState->inFifo.prepareToWrite(1, w1, wn1, w2, wn2);
                    if (wn1 > 0)
                    {
                        float* slot = laneState->inSlots.data() + static_cast<size_t>(w1) * slotFloats;
                        std::memcpy(slot, buffer->audiobuffer_r[left], static_cast<size_t>(frames) * sizeof(float));
                        std::memcpy(slot + frames, buffer->audiobuffer_r[right], static_cast<size_t>(frames) * sizeof(float));
                        laneState->inFifo.finishedWrite(1);
                        laneState->wake.signal();
                    }

                    int r1 = 0, rn1 = 0, r2 = 0, rn2 = 0;
                    laneState->outFifo.prepareToRead(1, r1, rn1, r2, rn2);
                    if (rn1 > 0)
                    {
                        const float* slot = laneState->outSlots.data() + static_cast<size_t>(r1) * slotFloats;
                        std::memcpy(buffer->audiobuffer_w[left], slot, static_cast<size_t>(frames) * sizeof(float));
                        std::memcpy(buffer->audiobuffer_w[right], slot + frames, static_cast<size_t>(frames) * sizeof(float));
                        laneState->outFifo.finishedRead(1);
                    }
                    else
                    {
                        // The worker is late: silence for this frame (only this strip glitches).
                        std::memset(buffer->audiobuffer_w[left], 0, static_cast<size_t>(frames) * sizeof(float));
                        std::memset(buffer->audiobuffer_w[right], 0, static_cast<size_t>(frames) * sizeof(float));
                        laneState->underruns.fetch_add(1, std::memory_order_relaxed);
                    }
                    continue;
                }

                float* inL = laneState->scratch.data();
                float* inR = laneState->scratch.data() + kMaxFrame;
                std::memcpy(inL, buffer->audiobuffer_r[left], static_cast<size_t>(frames) * sizeof(float));
                std::memcpy(inR, buffer->audiobuffer_r[right], static_cast<size_t>(frames) * sizeof(float));

                processFrame(*laneState, inL, inR, buffer->audiobuffer_w[left], buffer->audiobuffer_w[right], frames, readyRate_.load());
            }
            return 0;
        }

        default:
            return 0;
    }
}
}
