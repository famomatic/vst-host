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
    api_.reset(); // stops, unregisters, logs out and unloads the DLL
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
    return result;
}

void VoicemeeterBridge::setReady(double sampleRate, int frameSize) noexcept
{
    readyRate_.store(sampleRate);
    readyFrame_.store(frameSize);
    ready_.store(true);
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

                float* inL = laneState->scratch.data();
                float* inR = laneState->scratch.data() + kMaxFrame;
                std::memcpy(inL, buffer->audiobuffer_r[left], static_cast<size_t>(frames) * sizeof(float));
                std::memcpy(inR, buffer->audiobuffer_r[right], static_cast<size_t>(frames) * sizeof(float));

                const float* in[2] = { inL, inR };
                float* out[2] = { buffer->audiobuffer_w[left], buffer->audiobuffer_w[right] };
                const juce::AudioIODeviceCallbackContext context {};
                laneState->lane.engine->audioDeviceIOCallbackWithContext(in, 2, out, 2, frames, context);

                float pin = 0.0f, pout = 0.0f;
                for (int i = 0; i < frames; ++i)
                {
                    pin = std::max({ pin, std::abs(inL[i]), std::abs(inR[i]) });
                    pout = std::max({ pout, std::abs(out[0][i]), std::abs(out[1][i]) });
                }
                if (pin > laneState->peakIn.load(std::memory_order_relaxed)) laneState->peakIn.store(pin, std::memory_order_relaxed);
                if (pout > laneState->peakOut.load(std::memory_order_relaxed)) laneState->peakOut.store(pout, std::memory_order_relaxed);
                laneState->processed.fetch_add(1, std::memory_order_relaxed);
            }
            return 0;
        }

        default:
            return 0;
    }
}
}
