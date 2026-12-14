#include "persist/Config.h"

namespace host::persist
{
    void Config::setPluginDirectories(const std::vector<juce::File>& dirs)
    {
        pluginDirectories = dirs;
    }

    bool Config::load(const juce::File& file)
    {
        if (! file.existsAsFile())
            return false;

        juce::String jsonText = file.loadFileAsString();
        juce::var root;
        auto result = juce::JSON::parse(jsonText, root);
        if (result.failed())
            return false;

        if (auto* object = root.getDynamicObject())
        {
            engineSettings.sampleRate = object->getProperty("sampleRate");
            engineSettings.blockSize = static_cast<int>(object->getProperty("blockSize"));
            engineSettings.resamplerQuality = static_cast<int>(object->getProperty("resamplerQuality"));
            // Legacy files omit PDC/resampler fields; fall back to defaults so
            // old configs still load cleanly.
            if (engineSettings.resamplerQuality <= 0)
                engineSettings.resamplerQuality = 2;
            // Only override the default (true) when the key is actually
            // present. A missing key returns void, and static_cast<bool>(void)
            // would silently set pdcEnabled to false instead of keeping the
            // default.
            if (auto pdcVar = object->getProperty("pdcEnabled"); ! pdcVar.isVoid())
                engineSettings.pdcEnabled = static_cast<bool>(pdcVar);

            if (auto v = object->getProperty("pluginAsyncBlocks"); ! v.isVoid())
                engineSettings.pluginAsyncBlocks = static_cast<int>(v);
            if (auto v = object->getProperty("pluginMaxSampleRate"); ! v.isVoid())
                engineSettings.pluginMaxSampleRate = static_cast<double>(v);

            if (auto v = object->getProperty("voicemeeterEnabled"); ! v.isVoid())
                engineSettings.voicemeeterEnabled = static_cast<bool>(v);
            if (auto v = object->getProperty("voicemeeterStrip"); ! v.isVoid())
                engineSettings.voicemeeterStrip = static_cast<int>(v);
            if (auto v = object->getProperty("voicemeeterExtraStrips"); ! v.isVoid())
                engineSettings.voicemeeterExtraStrips = static_cast<int>(v);
            if (auto v = object->getProperty("voicemeeterBufferFrames"); ! v.isVoid())
                engineSettings.voicemeeterBufferFrames = static_cast<int>(v);
            if (auto v = object->getProperty("listView"); ! v.isVoid())
                engineSettings.listView = static_cast<bool>(v);

            pluginDirectories.clear();
            if (auto* arr = object->getProperty("pluginDirectories").getArray())
            {
                for (auto& entry : *arr)
                    pluginDirectories.emplace_back(entry.toString());
            }

            if (auto presetValue = object->getProperty("defaultPreset"); presetValue.isString())
                defaultPreset = juce::File(presetValue.toString());
            else
                defaultPreset = juce::File();

            if (auto languageValue = object->getProperty("language"); languageValue.isString())
                language = languageValue.toString();

            if (auto stateValue = object->getProperty("audioDeviceState"); stateValue.isString())
                audioDeviceState = stateValue.toString();
        }

        return true;
    }

    bool Config::save(const juce::File& file) const
    {
        juce::DynamicObject::Ptr obj(new juce::DynamicObject());
        obj->setProperty("sampleRate", engineSettings.sampleRate);
        obj->setProperty("blockSize", engineSettings.blockSize);
        obj->setProperty("resamplerQuality", engineSettings.resamplerQuality);
        obj->setProperty("pdcEnabled", engineSettings.pdcEnabled);
        obj->setProperty("voicemeeterEnabled", engineSettings.voicemeeterEnabled);
        obj->setProperty("voicemeeterStrip", engineSettings.voicemeeterStrip);
        obj->setProperty("voicemeeterExtraStrips", engineSettings.voicemeeterExtraStrips);
        obj->setProperty("voicemeeterBufferFrames", engineSettings.voicemeeterBufferFrames);
        obj->setProperty("listView", engineSettings.listView);
        obj->setProperty("pluginAsyncBlocks", engineSettings.pluginAsyncBlocks);
        obj->setProperty("pluginMaxSampleRate", engineSettings.pluginMaxSampleRate);

        juce::Array<juce::var> directories;
        for (auto& dir : pluginDirectories)
            directories.add(dir.getFullPathName());

        obj->setProperty("pluginDirectories", juce::var(directories));
        obj->setProperty("defaultPreset", defaultPreset.getFullPathName());
        obj->setProperty("language", language);
        obj->setProperty("audioDeviceState", audioDeviceState);
        auto json = juce::JSON::toString(juce::var(obj.get()), true);
        return file.replaceWithText(json);
    }
}
