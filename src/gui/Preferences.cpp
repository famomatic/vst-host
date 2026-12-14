#include "gui/Preferences.h"

#include <algorithm>
#include <cmath>

#include "audio/VoicemeeterBridge.h"
#include "util/Localization.h"

namespace host::gui
{
    using host::i18n::tr;
    namespace
    {
        void reportAudioDeviceError(const juce::String& action, const juce::String& error, bool showAlert)
        {
            if (error.isEmpty())
                return;

            const auto message = "Audio device operation failed (" + action + "): " + error;
            juce::Logger::writeToLog(message);

            if (showAlert)
            {
                juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                                       host::i18n::tr("dialog.audioSettings.title"),
                                                       message);
            }
        }
    }

    PreferencesComponent::PreferencesComponent(host::audio::DeviceEngine& engine,
                                               std::shared_ptr<host::plugin::PluginScanner> scanner,
                                               juce::AudioDeviceManager& manager,
                                               host::persist::Config& configIn,
                                               std::function<void(const host::persist::Config&)> onConfigChangedIn,
                                               VoicemeeterHooks voicemeeterHooksIn)
        : deviceEngine(engine),
          pluginScanner(std::move(scanner)),
          deviceManager(manager),
          config(configIn),
          onConfigChanged(std::move(onConfigChangedIn)),
          vm(std::move(voicemeeterHooksIn))
    {
        setSize(680, 620);
        addAndMakeVisible(tabs);
        buildAudioTab();
        buildPluginTab();
        buildStartupTab();
        buildVoicemeeterTab();
        pluginPathList.setRowHeight(24);
        host::i18n::manager().addChangeListener(this);
        // The AudioDeviceSelectorComponent mutates the device setup directly;
        // listen to the manager so we can persist sample rate / buffer size /
        // device choices back into Config and keep the control-panel button
        // state in sync after every change.
        deviceManager.addChangeListener(this);
        updateDefaultPresetDisplay();
        applyTranslations();
    }

    PreferencesComponent::~PreferencesComponent()
    {
        host::i18n::manager().removeChangeListener(this);
        deviceManager.removeChangeListener(this);
    }

    void PreferencesComponent::paint(juce::Graphics& g)
    {
        g.fillAll(juce::Colours::darkgrey);
    }

    void PreferencesComponent::resized()
    {
        tabs.setBounds(getLocalBounds().reduced(10));
        layoutAudioTab();
        layoutPluginTab();
        layoutStartupTab();
        layoutVoicemeeterTab();
    }

    void PreferencesComponent::parentHierarchyChanged()
    {
        if (auto* window = findParentComponentOfClass<juce::ResizableWindow>())
        {
            // Tall enough for the embedded device selector plus the
            // host-engine rows (resampler / PDC / control panel) below it.
            window->setResizeLimits(680, 620, 4096, 4096);
            window->setSize(std::max(window->getWidth(), 680), std::max(window->getHeight(), 620));
        }
    }

    void PreferencesComponent::buildAudioTab()
    {
        audioTab = new juce::Component();
        auto configureLabel = [](juce::Label& label, const juce::String& text)
        {
            label.setText(text, juce::dontSendNotification);
            label.setJustificationType(juce::Justification::centredLeft);
            label.setColour(juce::Label::textColourId, juce::Colours::whitesmoke);
        };

        configureLabel(resamplerQualityLabel, tr("preferences.audio.resamplerQuality"));
        configureLabel(pdcLabel, tr("preferences.audio.pdc"));

        // Embed the full AudioDeviceSelectorComponent so the audio tab offers
        // the same detailed control as the standalone "Audio Device Settings"
        // dialog did: driver, input/output device, active channel count, sample
        // rate, buffer size, and visible-but-disabled input/output channel
        // toggles. This replaces the duplicated, less capable combo boxes that
        // previously lived here and could not toggle individual channels.
        deviceSelector = std::make_unique<juce::AudioDeviceSelectorComponent>(
            deviceManager, 0, 2, 0, 2, true, true, true, false);
        // Wrap in a Viewport so the (potentially tall) selector scrolls
        // instead of overflowing the tab and clipping the host-engine rows
        // below it. The selector keeps its own preferred size; the viewport
        // exposes whatever does not fit.
        deviceSelectorViewport = std::make_unique<juce::Viewport>();
        deviceSelectorViewport->setViewedComponent(deviceSelector.get(), false);
        deviceSelectorViewport->setScrollBarsShown(true, false);
        audioTab->addAndMakeVisible(*deviceSelectorViewport);

        audioTab->addAndMakeVisible(resamplerQualityLabel);
        audioTab->addAndMakeVisible(resamplerQualityBox);
        audioTab->addAndMakeVisible(pdcLabel);
        audioTab->addAndMakeVisible(pdcToggle);

        // Resampler quality: trades CPU for SRC accuracy between the device
        // sample rate and the engine sample rate.
        resamplerQualityBox.addItem(tr("preferences.audio.quality.linear"), 1);
        resamplerQualityBox.addItem(tr("preferences.audio.quality.catmull"), 2);
        resamplerQualityBox.addItem(tr("preferences.audio.quality.lagrange"), 3);
        resamplerQualityBox.addItem(tr("preferences.audio.quality.sinc"), 4);
        {
            const auto settings = config.getEngineSettings();
            // EngineSettings.resamplerQuality indexes: 0..3 map to item ids 1..4.
            const int itemId = std::clamp(settings.resamplerQuality + 1, 1, 4);
            resamplerQualityBox.setSelectedId(itemId, juce::dontSendNotification);
        }
        resamplerQualityBox.onChange = [this]
        {
            if (isUpdating)
                return;
            const auto selected = resamplerQualityBox.getSelectedId();
            if (selected <= 0)
                return;
            const int qualityIndex = selected - 1;
            auto cfg = deviceEngine.getEngineConfig();
            cfg.resamplerQuality = qualityIndex;
            deviceEngine.setEngineConfig(cfg);
            auto settings = config.getEngineSettings();
            settings.resamplerQuality = qualityIndex;
            config.setEngineSettings(settings);
            notifyConfigChanged();
        };

        // PDC: keep parallel chains sample-aligned with the longest path.
        pdcToggle.setToggleState(config.getEngineSettings().pdcEnabled,
                                 juce::dontSendNotification);
        pdcToggle.setColour(juce::ToggleButton::textColourId, juce::Colours::whitesmoke);
        pdcToggle.onClick = [this]
        {
            if (isUpdating)
                return;
            const bool enabled = pdcToggle.getToggleState();
            auto cfg = deviceEngine.getEngineConfig();
            cfg.pdcEnabled = enabled;
            deviceEngine.setEngineConfig(cfg);
            auto settings = config.getEngineSettings();
            settings.pdcEnabled = enabled;
            config.setEngineSettings(settings);
            notifyConfigChanged();
        };

        // ASIO (and some WASAPI) devices expose a vendor control panel for
        // hardware buffer / latch / exclusive-mode settings. Without it the
        // user cannot tune the low-latency path that makes ASIO / WASAPI
        // exclusive worthwhile, so it is surfaced here directly.
        controlPanelHint.setJustificationType(juce::Justification::centredLeft);
        controlPanelHint.setColour(juce::Label::textColourId, juce::Colours::lightgrey);
        audioTab->addAndMakeVisible(controlPanelButton);
        audioTab->addAndMakeVisible(controlPanelHint);
        controlPanelButton.onClick = [this]
        {
            auto* device = deviceManager.getCurrentAudioDevice();
            if (device == nullptr || ! device->hasControlPanel())
                return;

            // showControlPanel() may block (ASIO runs a modal loop). Disable
            // the button for the duration to avoid re-entrancy.
            controlPanelButton.setEnabled(false);
            const auto changed = device->showControlPanel();
            controlPanelButton.setEnabled(true);

            // ASIO control panels can change buffer size / sample rate behind
            // our back; re-applying the current setup forces the device to
            // reopen with the new hardware settings.
            if (changed)
            {
                juce::AudioDeviceManager::AudioDeviceSetup setup;
                deviceManager.getAudioDeviceSetup(setup);
                const auto error = deviceManager.setAudioDeviceSetup(setup, true);
                reportAudioDeviceError("setAudioDeviceSetup(afterControlPanel)", error, true);
                refreshEngineControls();
            }
        };
        refreshEngineControls();

        tabs.addTab(tr("preferences.tab.audio"), juce::Colours::grey, audioTab, true);
    }

    void PreferencesComponent::buildPluginTab()
    {
        pluginTab = new juce::Component();
        pluginTab->addAndMakeVisible(pluginPathList);
        pluginTab->addAndMakeVisible(addPathButton);
        pluginTab->addAndMakeVisible(removePathButton);
        pluginTab->addAndMakeVisible(rescanButton);

        addPathButton.setButtonText(tr("preferences.plugins.add"));
        removePathButton.setButtonText(tr("preferences.plugins.remove"));
        rescanButton.setButtonText(tr("preferences.plugins.rescan"));

        tabs.addTab(tr("preferences.tab.plugins"), juce::Colours::grey, pluginTab, true);

        pluginPaths = config.getPluginDirectories();

        if (pluginScanner)
            pluginScanner->setSearchPaths(pluginPaths);

        pluginPathList.updateContent();

        addPathButton.onClick = [this]
        {
            juce::FileChooser chooser(tr("fileChooser.pluginDirectory"), juce::File::getSpecialLocation(juce::File::userHomeDirectory));
            if (chooser.browseForDirectory())
            {
                auto dir = chooser.getResult();
                if (std::find(pluginPaths.begin(), pluginPaths.end(), dir) != pluginPaths.end())
                    return;

                pluginPaths.push_back(dir);
                if (pluginScanner)
                    pluginScanner->setSearchPaths(pluginPaths);
                config.setPluginDirectories(pluginPaths);
                notifyConfigChanged();
                pluginPathList.updateContent();
                pluginPathList.repaint();
            }
        };

        removePathButton.onClick = [this]
        {
            auto selected = pluginPathList.getSelectedRow();
            if (selected >= 0 && selected < static_cast<int>(pluginPaths.size()))
            {
                auto file = pluginPaths[static_cast<size_t>(selected)];
                pluginPaths.erase(pluginPaths.begin() + selected);
                if (pluginScanner)
                    pluginScanner->setSearchPaths(pluginPaths);
                config.setPluginDirectories(pluginPaths);
                notifyConfigChanged();
                pluginPathList.updateContent();
                pluginPathList.repaint();
            }
        };

        rescanButton.onClick = [this]
        {
            if (pluginScanner)
                pluginScanner->scanAsync();
        };
    }

    void PreferencesComponent::buildStartupTab()
    {
        startupTab = new juce::Component();
        auto configureLabel = [](juce::Label& label, const juce::String& text)
        {
            label.setText(text, juce::dontSendNotification);
            label.setJustificationType(juce::Justification::centredLeft);
            label.setColour(juce::Label::textColourId, juce::Colours::whitesmoke);
        };

        configureLabel(defaultPresetLabel, tr("preferences.startup.defaultPreset"));
        configureLabel(languageLabel, tr("preferences.startup.language"));
        defaultPresetValue.setJustificationType(juce::Justification::centredLeft);
        defaultPresetValue.setColour(juce::Label::textColourId, juce::Colours::lightgrey);

        choosePresetButton.onClick = [this]
        {
            juce::FileChooser chooser(tr("fileChooser.defaultPreset"), config.getDefaultPreset());
            if (chooser.browseForFileToOpen())
            {
                config.setDefaultPreset(chooser.getResult());
                updateDefaultPresetDisplay();
                notifyConfigChanged();
            }
        };

        clearPresetButton.onClick = [this]
        {
            config.clearDefaultPreset();
            updateDefaultPresetDisplay();
            notifyConfigChanged();
        };

        choosePresetButton.setButtonText(tr("preferences.startup.browse"));
        clearPresetButton.setButtonText(tr("preferences.startup.clear"));

        languageBox.onChange = [this]
        {
            const auto index = languageBox.getSelectedItemIndex();
            if (index < 0 || index >= languageCodes.size())
                return;

            const auto code = languageCodes[index];
            if (host::i18n::manager().setLanguage(code))
            {
                config.setLanguage(code);
                notifyConfigChanged();
            }
        };

        startupTab->addAndMakeVisible(defaultPresetLabel);
        startupTab->addAndMakeVisible(defaultPresetValue);
        startupTab->addAndMakeVisible(choosePresetButton);
        startupTab->addAndMakeVisible(clearPresetButton);
        startupTab->addAndMakeVisible(languageLabel);
        startupTab->addAndMakeVisible(languageBox);

        tabs.addTab(tr("preferences.tab.startup"), juce::Colours::grey, startupTab, true);
        refreshLanguageOptions();
    }

    void PreferencesComponent::buildVoicemeeterTab()
    {
        vmTab = new juce::Component();
        const auto stripLabel = [](int i) { return tr("menu.edit.voicemeeterStripItem").replace("%1", juce::String(i + 1)); };

        for (auto* label : { &vmHint, &vmPrimaryLabel, &vmExtraLabel, &vmEditLabel })
        {
            label->setJustificationType(juce::Justification::centredLeft);
            label->setColour(juce::Label::textColourId, juce::Colours::whitesmoke);
            vmTab->addAndMakeVisible(*label);
        }
        vmHint.setColour(juce::Label::textColourId, juce::Colours::lightgrey);

        for (int i = 0; i < 5; ++i)
        {
            vmPrimaryBox.addItem(stripLabel(i), i + 1);
            vmEditBox.addItem(stripLabel(i), i + 1);
            vmExtraToggles[i].setButtonText(stripLabel(i));
            vmTab->addAndMakeVisible(vmExtraToggles[i]);
            vmExtraToggles[i].onClick = [this, i]
            {
                if (isUpdating)
                    return;
                auto settings = config.getEngineSettings();
                if (vmExtraToggles[i].getToggleState())
                    settings.voicemeeterExtraStrips |= (1 << i);
                else
                    settings.voicemeeterExtraStrips &= ~(1 << i);
                config.setEngineSettings(settings);
                if (vm.stripsChanged)
                    vm.stripsChanged();
                refreshVoicemeeterControls();
            };
        }

        vmEnableToggle.onClick = [this]
        {
            if (isUpdating)
                return;
            if (vm.setEnabled)
                vm.setEnabled(vmEnableToggle.getToggleState());
            refreshVoicemeeterControls(); // reflects a failed start too
        };

        vmPrimaryBox.onChange = [this]
        {
            if (isUpdating || vmPrimaryBox.getSelectedId() <= 0)
                return;
            auto settings = config.getEngineSettings();
            settings.voicemeeterStrip = vmPrimaryBox.getSelectedId() - 1;
            settings.voicemeeterExtraStrips &= ~(1 << settings.voicemeeterStrip); // primary is never also an extra
            config.setEngineSettings(settings);
            if (vm.stripsChanged)
                vm.stripsChanged();
            refreshVoicemeeterControls();
        };

        vmEditBox.onChange = [this]
        {
            if (isUpdating || vmEditBox.getSelectedId() <= 0)
                return;
            if (vm.showLane)
                vm.showLane(vmEditBox.getSelectedId() - 1);
        };

        vmTab->addAndMakeVisible(vmEnableToggle);
        vmTab->addAndMakeVisible(vmPrimaryBox);
        vmTab->addAndMakeVisible(vmEditBox);

        tabs.addTab(tr("preferences.tab.voicemeeter"), juce::Colours::grey, vmTab, true);
        refreshVoicemeeterControls();
    }

    void PreferencesComponent::refreshVoicemeeterControls()
    {
        const juce::ScopedValueSetter<bool> guard(isUpdating, true);
        const auto settings = config.getEngineSettings();
        const bool installed = host::audio::VoicemeeterBridge::isInstalled();
        const bool active = vm.isActive && vm.isActive();

        vmEnableToggle.setEnabled(installed && static_cast<bool>(vm.setEnabled));
        vmEnableToggle.setToggleState(active, juce::dontSendNotification);
        vmPrimaryBox.setSelectedId(settings.voicemeeterStrip + 1, juce::dontSendNotification);
        for (int i = 0; i < 5; ++i)
        {
            vmExtraToggles[i].setEnabled(i != settings.voicemeeterStrip);
            vmExtraToggles[i].setToggleState(i != settings.voicemeeterStrip && (settings.voicemeeterExtraStrips & (1 << i)) != 0,
                                             juce::dontSendNotification);
        }

        // The editor can only show strips that currently have a lane.
        const auto lanes = vm.laneStrips ? vm.laneStrips() : std::vector<int>();
        for (int i = 0; i < 5; ++i)
            vmEditBox.setItemEnabled(i + 1, active && std::find(lanes.begin(), lanes.end(), i) != lanes.end());
        vmEditBox.setEnabled(active);
        vmEditBox.setSelectedId((vm.editStrip ? vm.editStrip() : 0) + 1, juce::dontSendNotification);
    }

    void PreferencesComponent::layoutVoicemeeterTab()
    {
        if (vmTab == nullptr)
            return;

        auto area = vmTab->getLocalBounds().reduced(20);
        vmEnableToggle.setBounds(area.removeFromTop(30));
        vmHint.setBounds(area.removeFromTop(44));
        area.removeFromTop(10);
        auto row = area.removeFromTop(32);
        vmPrimaryLabel.setBounds(row.removeFromLeft(200));
        vmPrimaryBox.setBounds(row.removeFromLeft(160).reduced(4));
        area.removeFromTop(10);
        vmExtraLabel.setBounds(area.removeFromTop(28));
        for (int i = 0; i < 5; ++i)
            vmExtraToggles[i].setBounds(area.removeFromTop(26).withTrimmedLeft(20));
        area.removeFromTop(10);
        row = area.removeFromTop(32);
        vmEditLabel.setBounds(row.removeFromLeft(200));
        vmEditBox.setBounds(row.removeFromLeft(160).reduced(4));
    }

    void PreferencesComponent::refreshEngineControls()
    {
        // Note: we intentionally do NOT set isUpdating here. isUpdating guards
        // the combo-box onChange callbacks that we no longer use; the device
        // change comes from the embedded AudioDeviceSelectorComponent and we
        // want to react to it (persisting the new state) rather than ignore it.
        // persistingDeviceState_ prevents the save from re-triggering this
        // callback recursively.
        if (persistingDeviceState_)
            return;

        auto* device = deviceManager.getCurrentAudioDevice();
        const bool supported = (device != nullptr && device->hasControlPanel());

        controlPanelButton.setEnabled(supported);
        controlPanelButton.setButtonText(tr("preferences.audio.controlPanel"));

        if (supported)
        {
            controlPanelHint.setText(tr("preferences.audio.controlPanelHint"),
                                     juce::dontSendNotification);
        }
        else
        {
            controlPanelHint.setText(tr("preferences.audio.controlPanelUnavailable"),
                                     juce::dontSendNotification);
        }

        // The AudioDeviceSelectorComponent can change sample rate / buffer
        // size / active channels. Mirror those into the device engine config
        // and persist them so the choice survives a restart. DeviceEngine is
        // already registered as an AudioIODeviceCallback, so it picks up the
        // new format from audioDeviceAboutToStart; we additionally push the
        // engine config so resampler ratios and the persisted config stay
        // aligned with whatever the selector just applied.
        juce::AudioDeviceManager::AudioDeviceSetup setup;
        deviceManager.getAudioDeviceSetup(setup);

        auto cfg = deviceEngine.getEngineConfig();
        bool changed = false;
        if (device != nullptr)
        {
            const double deviceRate = device->getCurrentSampleRate();
            const int deviceBlock = device->getCurrentBufferSizeSamples();
            if (deviceRate > 0.0 && std::abs(deviceRate - cfg.sampleRate) > 0.5)
            {
                cfg.sampleRate = deviceRate;
                changed = true;
            }
            if (deviceBlock > 0 && deviceBlock != cfg.blockSize)
            {
                cfg.blockSize = deviceBlock;
                changed = true;
            }
        }

        if (changed)
        {
            deviceEngine.setEngineConfig(cfg);
            config.setEngineSettings({ cfg.sampleRate, cfg.blockSize });
        }

        // Always persist on any device change so the user's input device /
        // channel selection is saved immediately. notifyConfigChanged calls
        // onConfigChanged -> saveConfiguration(), which now also stores the
        // full AudioDeviceManager XML state.
        persistingDeviceState_ = true;
        notifyConfigChanged();
        persistingDeviceState_ = false;
    }

    void PreferencesComponent::layoutAudioTab()
    {
        if (audioTab == nullptr)
            return;

        auto area = audioTab->getLocalBounds().reduced(20);
        const auto labelWidth = 200;
        const auto rowHeight = 48;
        const auto controlInset = 6;

        // Layout top-to-bottom so each region consumes its own slice of the
        // tab and nothing overlaps. Previously withTrimmedBottom returned a
        // copy and left `area` untouched, so the selector and the engine rows
        // were stacked on top of each other.
        const int selectorHeight = juce::jlimit(220, 420, area.getHeight() / 2);
        if (deviceSelectorViewport != nullptr)
        {
            auto selectorArea = area.removeFromTop(selectorHeight).reduced(controlInset);
            deviceSelectorViewport->setBounds(selectorArea);
            // Let the selector use its preferred width and at least the
            // viewport's height so short selectors do not leave a gap.
            if (deviceSelector != nullptr)
            {
                const int prefW = deviceSelector->getWidth();
                const int prefH = juce::jmax(deviceSelector->getHeight(),
                                             selectorArea.getHeight());
                deviceSelector->setSize(juce::jmax(prefW, selectorArea.getWidth()), prefH);
            }
        }
        area.removeFromTop(12);

        auto layoutRow = [&](juce::Label& label, juce::Component& field)
        {
            auto row = area.removeFromTop(rowHeight);
            auto labelArea = row.removeFromLeft(labelWidth);
            label.setBounds(labelArea);
            field.setBounds(row.reduced(0, controlInset));
            area.removeFromTop(8);
        };

        layoutRow(resamplerQualityLabel, resamplerQualityBox);
        layoutRow(pdcLabel, pdcToggle);

        // Control panel row: ASIO / WASAPI-exclusive vendor panel.
        auto controlRow = area.removeFromTop(rowHeight);
        controlPanelButton.setBounds(controlRow.removeFromLeft(labelWidth).reduced(0, controlInset));
        controlPanelHint.setBounds(controlRow.reduced(0, controlInset));
        area.removeFromTop(8);
    }

    void PreferencesComponent::layoutPluginTab()
    {
        if (pluginTab == nullptr)
            return;

        auto area = pluginTab->getLocalBounds().reduced(10);
        auto controls = area.removeFromBottom(32);
        addPathButton.setBounds(controls.removeFromLeft(100).reduced(2));
        removePathButton.setBounds(controls.removeFromLeft(100).reduced(2));
        rescanButton.setBounds(controls.removeFromLeft(100).reduced(2));
        pluginPathList.setBounds(area);
    }

    void PreferencesComponent::layoutStartupTab()
    {
        if (startupTab == nullptr)
            return;

        auto area = startupTab->getLocalBounds().reduced(20);

        auto presetRow = area.removeFromTop(36);
        defaultPresetLabel.setBounds(presetRow.removeFromLeft(150));

        auto presetButtons = presetRow.removeFromRight(220);
        choosePresetButton.setBounds(presetButtons.removeFromLeft(140).reduced(4));
        clearPresetButton.setBounds(presetButtons.reduced(4));
        defaultPresetValue.setBounds(presetRow.reduced(4));

        area.removeFromTop(12);
        auto languageRow = area.removeFromTop(32);
        languageLabel.setBounds(languageRow.removeFromLeft(150));
        languageBox.setBounds(languageRow.reduced(4));
    }

    int PreferencesComponent::getNumRows()
    {
        return static_cast<int>(pluginPaths.size());
    }

    void PreferencesComponent::paintListBoxItem(int row, juce::Graphics& g, int width, int height, bool rowIsSelected)
    {
        if (row < 0 || row >= getNumRows())
            return;

        auto bounds = juce::Rectangle<int>(0, 0, width, height);
        g.setColour(rowIsSelected ? juce::Colours::darkorange : juce::Colours::transparentBlack);
        g.fillRect(bounds);
        g.setColour(juce::Colours::white);
        g.drawText(pluginPaths[static_cast<size_t>(row)].getFullPathName(), bounds.reduced(4), juce::Justification::centredLeft);
    }

    void PreferencesComponent::applyTranslations()
    {
        resamplerQualityLabel.setText(tr("preferences.audio.resamplerQuality"), juce::dontSendNotification);
        pdcLabel.setText(tr("preferences.audio.pdc"), juce::dontSendNotification);
        pdcToggle.setButtonText(tr("preferences.audio.pdc"));

        controlPanelButton.setButtonText(tr("preferences.audio.controlPanel"));
        controlPanelHint.setText(tr("preferences.audio.controlPanelHint"), juce::dontSendNotification);

        defaultPresetLabel.setText(tr("preferences.startup.defaultPreset"), juce::dontSendNotification);
        languageLabel.setText(tr("preferences.startup.language"), juce::dontSendNotification);

        addPathButton.setButtonText(tr("preferences.plugins.add"));
        removePathButton.setButtonText(tr("preferences.plugins.remove"));
        rescanButton.setButtonText(tr("preferences.plugins.rescan"));
        choosePresetButton.setButtonText(tr("preferences.startup.browse"));
        clearPresetButton.setButtonText(tr("preferences.startup.clear"));

        if (tabs.getNumTabs() >= 1)
            tabs.setTabName(0, tr("preferences.tab.audio"));
        if (tabs.getNumTabs() >= 2)
            tabs.setTabName(1, tr("preferences.tab.plugins"));
        if (tabs.getNumTabs() >= 3)
            tabs.setTabName(2, tr("preferences.tab.startup"));
        if (tabs.getNumTabs() >= 4)
            tabs.setTabName(3, tr("preferences.tab.voicemeeter"));
        vmEnableToggle.setButtonText(tr("preferences.voicemeeter.enable"));
        vmHint.setText(tr("preferences.voicemeeter.hint"), juce::dontSendNotification);
        vmPrimaryLabel.setText(tr("menu.edit.voicemeeterStrip"), juce::dontSendNotification);
        vmExtraLabel.setText(tr("menu.edit.voicemeeterExtra"), juce::dontSendNotification);
        vmEditLabel.setText(tr("menu.edit.voicemeeterEdit"), juce::dontSendNotification);

        refreshLanguageOptions();
        updateDefaultPresetDisplay();
    }

    void PreferencesComponent::refreshLanguageOptions()
    {
        const auto currentLanguage = host::i18n::manager().getLanguage();
        languageCodes.clear();
        languageBox.clear(juce::dontSendNotification);

        auto languages = host::i18n::manager().getAvailableLanguages();
        int itemId = 1;
        int selectedId = 0;

        for (const auto& entry : languages)
        {
            juce::String displayName = entry.second;
            if (entry.first.equalsIgnoreCase("en"))
                displayName = tr("preferences.language.english");
            else if (entry.first.equalsIgnoreCase("ko"))
                displayName = tr("preferences.language.korean");

            languageBox.addItem(displayName, itemId);
            languageCodes.add(entry.first);
            if (entry.first.equalsIgnoreCase(currentLanguage))
                selectedId = itemId;
            ++itemId;
        }

        if (selectedId == 0 && languageBox.getNumItems() > 0)
            selectedId = 1;

        if (selectedId != 0)
            languageBox.setSelectedId(selectedId, juce::dontSendNotification);
    }

    void PreferencesComponent::changeListenerCallback(juce::ChangeBroadcaster* source)
    {
        if (source == &deviceManager)
        {
            // A device change came from the embedded selector (or the vendor
            // control panel). Refresh the engine/control-panel state and
            // persist the new settings. refreshEngineControls guards itself
            // against recursion via persistingDeviceState_.
            refreshEngineControls();
        }
        else if (source == &host::i18n::manager())
            applyTranslations();
    }

    void PreferencesComponent::updateDefaultPresetDisplay()
    {
        const auto preset = config.getDefaultPreset();
        if (preset.getFullPathName().isEmpty())
        {
            defaultPresetValue.setText(tr("preferences.startup.noPreset"), juce::dontSendNotification);
            defaultPresetValue.setColour(juce::Label::textColourId, juce::Colours::lightgrey);
            return;
        }

        const bool exists = preset.existsAsFile();
        juce::String display = exists
                                    ? preset.getFullPathName()
                                    : tr("preferences.startup.missingPreset").replace("%1", preset.getFullPathName());

        defaultPresetValue.setText(display, juce::dontSendNotification);
        defaultPresetValue.setColour(juce::Label::textColourId, exists ? juce::Colours::whitesmoke : juce::Colours::orange);
    }

    void PreferencesComponent::notifyConfigChanged()
    {
        // Preserve the full engine settings (resampler quality / PDC) rather
        // than overwriting them with defaults via a partial EngineSettings
        // aggregate. Copy the current config, update only the format fields,
        // then persist.
        auto settings = config.getEngineSettings();
        const auto cfg = deviceEngine.getEngineConfig();
        settings.sampleRate = cfg.sampleRate;
        settings.blockSize = cfg.blockSize;
        config.setEngineSettings(settings);
        if (onConfigChanged)
            onConfigChanged(config);
    }
}
