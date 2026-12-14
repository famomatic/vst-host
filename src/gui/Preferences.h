#pragma once

#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <vector>
#include <functional>

#include "audio/DeviceEngine.h"
#include "host/PluginScanner.h"
#include "persist/Config.h"

namespace host::gui
{
    // Voicemeeter callback mode lives in MainWindow; the preferences tab drives it through these.
    struct VoicemeeterHooks
    {
        std::function<bool()> isActive;
        std::function<void(bool)> setEnabled;
        std::function<void()> stripsChanged;          // primary/extra strip selection was edited in config
        std::function<std::vector<int>()> laneStrips; // strips that currently have a lane (empty when inactive)
        std::function<int()> editStrip;               // strip whose graph the editor shows
        std::function<void(int)> showLane;
    };

    class PreferencesComponent : public juce::Component,
                                 private juce::ListBoxModel,
                                 private juce::ChangeListener
    {
    public:
        PreferencesComponent(host::audio::DeviceEngine& engine,
                             std::shared_ptr<host::plugin::PluginScanner> scanner,
                             juce::AudioDeviceManager& deviceManager,
                             host::persist::Config& configIn,
                             std::function<void(const host::persist::Config&)> onConfigChangedIn,
                             VoicemeeterHooks voicemeeterHooksIn = {});
        ~PreferencesComponent() override;

        void paint(juce::Graphics& g) override;
        void resized() override;
        void parentHierarchyChanged() override;

    private:
        void buildAudioTab();
        void buildPluginTab();
        void buildStartupTab();
        void buildVoicemeeterTab();
        void layoutVoicemeeterTab();
        void refreshVoicemeeterControls();
        void layoutAudioTab();
        void layoutPluginTab();
        void layoutStartupTab();
        void updateDefaultPresetDisplay();
        void notifyConfigChanged();
        void applyTranslations();
        void refreshLanguageOptions();
        void refreshEngineControls();
        int getNumRows() override;
        void paintListBoxItem(int row, juce::Graphics& g, int width, int height, bool rowIsSelected) override;
        void changeListenerCallback(juce::ChangeBroadcaster* source) override;

        host::audio::DeviceEngine& deviceEngine;
        std::shared_ptr<host::plugin::PluginScanner> pluginScanner;
        juce::AudioDeviceManager& deviceManager;
        host::persist::Config& config;
        std::function<void(const host::persist::Config&)> onConfigChanged;
        VoicemeeterHooks vm;
        juce::Component* vmTab { nullptr };
        juce::ToggleButton vmEnableToggle;
        juce::Label vmHint, vmPrimaryLabel, vmExtraLabel, vmEditLabel;
        juce::ComboBox vmPrimaryBox, vmEditBox;
        juce::ToggleButton vmExtraToggles[5];

        juce::TabbedComponent tabs { juce::TabbedButtonBar::TabsAtTop };
        juce::Component* audioTab { nullptr };
        juce::Component* pluginTab { nullptr };
        juce::Component* startupTab { nullptr };
        juce::ComboBox resamplerQualityBox;
        juce::ToggleButton pdcToggle { "PDC" };
        juce::Label resamplerQualityLabel;
        juce::Label pdcLabel;
        juce::TextButton controlPanelButton { "Control Panel" };
        juce::Label controlPanelHint;
        std::unique_ptr<juce::AudioDeviceSelectorComponent> deviceSelector;
        std::unique_ptr<juce::Viewport> deviceSelectorViewport;
        juce::ListBox pluginPathList { "PluginPaths", this };
        juce::TextButton addPathButton { "Add" };
        juce::TextButton removePathButton { "Remove" };
        juce::TextButton rescanButton { "Rescan" };
        juce::Label defaultPresetLabel;
        juce::Label defaultPresetValue;
        juce::TextButton choosePresetButton { "Browse" };
        juce::TextButton clearPresetButton { "Clear" };
        juce::Label languageLabel;
        juce::ComboBox languageBox;
        juce::StringArray languageCodes;
        std::vector<juce::File> pluginPaths;
        bool isUpdating { false };
        bool persistingDeviceState_ { false };
    };
}
