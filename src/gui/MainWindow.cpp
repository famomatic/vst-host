#include "gui/MainWindow.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <vector>

#include <juce_audio_processors/juce_audio_processors.h>

#include "host/PluginHost.h"
#include <juce_audio_utils/juce_audio_utils.h>

#include "graph/Nodes/AudioIn.h"
#include "graph/Nodes/AudioOut.h"
#include "graph/Nodes/GainNode.h"
#include "graph/Nodes/Merge.h"
#include "graph/Nodes/NoiseProfileNode.h"
#include "graph/Nodes/Mix.h"
#include "graph/Nodes/Split.h"
#include "graph/Nodes/VstFx.h"
#include "graph/Node.h"
#include "gui/ConsoleWindow.h"
#include "gui/PluginSettingsComponent.h"
#include "persist/Project.h"
#include "util/Localization.h"

#include "gui/PluginEditorSizing.h"

    namespace
    {
    // DocumentWindow that reports close via a callback, since closeButtonPressed
    // is a virtual override rather than a public member.
    class CloseableDocumentWindow : public juce::DocumentWindow
    {
    public:
        using CloseCallback = std::function<void()>;
        CloseableDocumentWindow(const juce::String& name, juce::Colour bg, int buttons, CloseCallback cb)
            : juce::DocumentWindow(name, bg, buttons), onClose(std::move(cb)) {}
        void closeButtonPressed() override { if (onClose) onClose(); }
    private:
        CloseCallback onClose;
    };
    }

namespace
{
    enum MenuItem
    {
        menuOpen = 1,
        menuSave,
        menuNewEmpty,
        menuPreferences,
        menuRescan,
        menuExit,
        menuHelpShow,
        menuViewConsole,
        menuViewChainPresets,
        menuViewGraph,
        menuViewList
    };

   constexpr int kPluginSettingsMinWidth = 480;
   constexpr int kPluginSettingsMinHeight = 460;
   constexpr int kPluginSettingsMaxWidth = 2048;
   constexpr int kPluginSettingsMaxHeight = 1400;
}

class MainWindow::TrayIcon : public juce::SystemTrayIconComponent
{
public:
    explicit TrayIcon(MainWindow& ownerIn) : owner(ownerIn)
    {
        auto colourImage = createIconImage();
        juce::Image templateImage;
        setIconImage(colourImage, templateImage);
        setIconTooltip(host::i18n::tr("app.title"));
    }

    void mouseDown(const juce::MouseEvent& event) override
    {
        if (event.mods.isPopupMenu())
        {
            showMenu();
        }
        else if (event.mods.isLeftButtonDown())
        {
            owner.toggleVisibilityFromTray();
        }
    }

    void mouseUp(const juce::MouseEvent& event) override
    {
        if (event.mods.isPopupMenu())
            showMenu();
    }

private:
    static juce::Image createIconImage()
    {
        constexpr int size = 64;
        juce::Image image(juce::Image::ARGB, size, size, true);
        juce::Graphics g(image);
        auto bounds = image.getBounds().toFloat().reduced(4.0f);
        g.setColour(juce::Colours::black.withAlpha(0.4f));
        g.fillEllipse(bounds);
        g.setColour(juce::Colours::darkorange);
        g.fillEllipse(bounds.reduced(6.0f));
        g.setColour(juce::Colours::white.withAlpha(0.85f));
        g.setFont(juce::FontOptions().withHeight(28.0f).withStyle("Bold"));
        g.drawFittedText("V", bounds.toNearestInt(), juce::Justification::centred, 1);
        return image;
    }

    void showMenu()
    {
        juce::PopupMenu menu;
        enum TrayCommands
        {
            toggleWindow = 1,
            openSettings = 2,
            exitApp = 3
        };

        const bool windowVisible = owner.isVisible() && ! owner.hiddenToTray;
        menu.addItem(toggleWindow, windowVisible ? host::i18n::tr("tray.hide") : host::i18n::tr("tray.show"));
        menu.addItem(openSettings, host::i18n::tr("tray.settings"));
        menu.addSeparator();
        menu.addItem(exitApp, host::i18n::tr("tray.exit"));

        menu.showMenuAsync(juce::PopupMenu::Options(),
                           [this](int result)
                           {
                               switch (result)
                               {
                                   case toggleWindow: owner.toggleVisibilityFromTray(); break;
                                   case openSettings: owner.showSettingsFromTray(); break;
                                   case exitApp: owner.exitApplication(); break;
                                   default: break;
                               }
                           });
    }

    MainWindow& owner;
};

// Saves the session periodically so a crash or hang loses at most a few seconds
// of changes (plug-in settings are only captured when the session is saved).
class MainWindow::LatencyTimer final : private juce::Timer
{
public:
    explicit LatencyTimer(MainWindow& ownerIn) : owner(ownerIn) { startTimer(2000); }
    ~LatencyTimer() override { stopTimer(); }

private:
    void timerCallback() override { owner.updateLatencyReadout(); }
    MainWindow& owner;
};

class MainWindow::AutosaveTimer final : private juce::Timer
{
public:
    explicit AutosaveTimer(MainWindow& ownerIn) : owner(ownerIn) { startTimer(15000); }
    ~AutosaveTimer() override { stopTimer(); }

private:
    void timerCallback() override { owner.saveLastSession(); }
    MainWindow& owner;
};

MainWindow::MainWindow()
    : juce::DocumentWindow(host::i18n::tr("app.title"), juce::Colours::darkgrey, juce::DocumentWindow::allButtons),
      graphEngine(std::make_shared<host::graph::GraphEngine>()),
      pluginScanner(std::make_shared<host::plugin::PluginScanner>()),
      deviceEngine()
{
    primaryGraph_ = graphEngine;
    setUsingNativeTitleBar(true);
    setResizable(true, true);

    // Load the persisted configuration before opening the audio device so the
    // saved driver / input / output device, sample rate, buffer size and
    // channel mask can be restored by AudioDeviceManager::initialise. Without
    // this the device reopens with defaults on every launch and the user's
    // input device choice is lost.
    loadConfiguration();

    deviceEngine.setGraph(graphEngine);

    // Restore the saved audio device state if we have one; otherwise let JUCE
    // pick sensible defaults (last arg = true).
    std::unique_ptr<juce::XmlElement> savedAudioState;
    const auto savedStateText = config.getAudioDeviceState();
    if (savedStateText.isNotEmpty())
        savedAudioState = juce::XmlDocument::parse(savedStateText);

    // If the saved state has no input device recorded (e.g. the user previously
    // closed the app with input deselected, or an early build wrote an empty
    // input name), drop the state entirely and let JUCE pick a default pair.
    // Otherwise initialise() restores the empty input and the input meter never
    // moves even though a mic is available.
    if (savedAudioState != nullptr)
    {
        const juce::String savedInput = savedAudioState->getStringAttribute("audioInputDeviceName");
        if (savedInput.isEmpty())
            savedAudioState.reset();
    }

    // selectDefaultDeviceOnFailure must be true when there is no saved state
    // so JUCE picks a working default input/output pair. Passing false here
    // (as the previous conditional did on first launch) left the device
    // unopened and the input meter never moved even after selecting a mic.
    const auto deviceInitError = deviceManager.initialise(2, 2, savedAudioState.get(), true);
    if (deviceInitError.isNotEmpty())
    {
        juce::Logger::writeToLog("Audio device initialization failed: " + deviceInitError);
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("dialog.audioSettings.title"),
                                               "Audio device initialization failed.\n" + deviceInitError);
    }

    deviceManager.addAudioCallback(&deviceEngine);

    pluginBrowser.setScanner(pluginScanner);
    pluginBrowser.setOnPluginChosen([this](const host::plugin::PluginInfo& info)
    {
        addPluginToGraph(info);
    });
    graphView.setGraph(graphEngine);
    graphView.setOnRequestNodeSettings([this](host::graph::GraphEngine::NodeId id)
    {
        openPluginSettings(id);
    });
    graphView.setOnRequestAddNode([this](const std::string& typeId)
    {
        addBuiltinNodeToGraph(typeId);
    });

    listView.setGraph(graphEngine);
    listView.setOnRequestNodeSettings([this](host::graph::GraphEngine::NodeId id) { openPluginSettings(id); });
    listView.setOnRequestAddNode([this](const std::string& typeId) { addBuiltinNodeToGraph(typeId); });
    listView.setOnGraphEdited([this] { graphView.refreshGraph(true); });
    listView.setOnRequestGraphView([this] { setListView(false); });

    leftPanel.addAndMakeVisible(pluginBrowser);
    rightPanel.addAndMakeVisible(graphView);
    rightPanel.addChildComponent(listView);
    setListView(config.getEngineSettings().listView);

    layoutManager.setItemLayout(0, 200, 400, 260);
    layoutManager.setItemLayout(1, 4, 8, 6);
    layoutManager.setItemLayout(2, 200, -0.9, -0.9);

    auto* content = new juce::Component();
    content->addAndMakeVisible(leftPanel);
    content->addAndMakeVisible(resizerBar);
    content->addAndMakeVisible(rightPanel);
    setContentOwned(content, true);

    setMenuBar(this);

    if (! loadStartupGraph())
        initialiseGraph();

    trayIcon = std::make_unique<TrayIcon>(*this);
    autosaveTimer_ = std::make_unique<AutosaveTimer>(*this);
    latencyTimer_ = std::make_unique<LatencyTimer>(*this);

    if (config.getEngineSettings().voicemeeterEnabled)
        juce::MessageManager::callAsync([safe = juce::Component::SafePointer<MainWindow>(this)]
                                        { if (safe != nullptr) safe->setVoicemeeterMode(true); });

    refreshTranslations();
    host::i18n::manager().addChangeListener(this);

    setCentrePosition(200, 200);
    setSize(1024, 768);
    setVisible(true);
}

MainWindow::~MainWindow()
{
    // Join the background session-load thread before touching any member it
    // captures via `this`. Without this, quitting during a slow plugin load
    // would leave the thread dereferencing destroyed members.
    autosaveTimer_.reset();
    latencyTimer_.reset();
    if (sessionLoadThread_.joinable())
        sessionLoadThread_.join();

    // Save while the Voicemeeter lanes still exist (each strip has its own
    // session file), then stop the callback before tearing anything down.
    saveLastSession();
    voicemeeter_.reset();
    vmLanes_.clear();
    graphEngine = primaryGraph_;
    saveConfiguration();
    host::i18n::manager().removeChangeListener(this);
    // Cancel any in-flight scan and join the worker before saving the cache.
    // Without this the worker thread could be writing the cache file
    // concurrently with the save below, corrupting it.
    if (pluginScanner)
    {
        pluginScanner->cancelScan();
        if (pluginCacheFile.getFullPathName().isNotEmpty())
            pluginScanner->saveCache(pluginCacheFile);
    }
    trayIcon.reset();
    setMenuBar(nullptr);
    deviceManager.removeAudioCallback(&deviceEngine);
}

void MainWindow::closeButtonPressed()
{
    if (trayIcon != nullptr)
        minimiseToTray();
    else
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
}

void MainWindow::resized()
{
    juce::DocumentWindow::resized();

    if (auto* content = getContentComponent())
    {
        auto area = content->getLocalBounds();
        juce::Component* comps[] = { &leftPanel, &resizerBar, &rightPanel };
        layoutManager.layOutComponents(comps, 3, area.getX(), area.getY(), area.getWidth(), area.getHeight(), false, true);
        pluginBrowser.setBounds(leftPanel.getLocalBounds());
        layoutRightPanel();
    }
}

void MainWindow::layoutRightPanel()
{
    auto area = rightPanel.getLocalBounds();
    graphView.setBounds(area);
    listView.setBounds(area);
}

void MainWindow::setListView(bool useList)
{
    auto settings = config.getEngineSettings();
    settings.listView = useList;
    config.setEngineSettings(settings);

    graphView.setVisible(! useList);
    listView.setVisible(useList);
    if (useList)
        listView.refresh();
    else
        graphView.refreshGraph(true);
    layoutRightPanel();
    menuItemsChanged();
}

void MainWindow::refreshViews(bool preservePositions)
{
    graphView.refreshGraph(preservePositions);
    listView.refresh();
}

juce::StringArray MainWindow::getMenuBarNames()
{
    juce::StringArray names;
    names.add(host::i18n::tr("menu.file"));
    names.add(host::i18n::tr("menu.edit"));
    names.add(host::i18n::tr("menu.view"));
    names.add(host::i18n::tr("menu.help"));
    return names;
}

juce::PopupMenu MainWindow::getMenuForIndex(int menuIndex, const juce::String&)
{
    juce::PopupMenu menu;

    if (menuIndex == 0)
    {
        menu.addItem(menuOpen, host::i18n::tr("menu.file.open"));
        menu.addItem(menuSave, host::i18n::tr("menu.file.save"));
        menu.addItem(menuNewEmpty, host::i18n::tr("menu.file.newEmpty"));
        menu.addSeparator();
        menu.addItem(menuPreferences, host::i18n::tr("menu.file.preferences"));
        menu.addSeparator();
        menu.addItem(menuExit, host::i18n::tr("menu.file.exit"));
    }
    else if (menuIndex == 1)
    {
        menu.addItem(menuRescan, host::i18n::tr("menu.edit.rescan"));
    }
   else if (menuIndex == 2)
   {
       menu.addItem(menuViewGraph, host::i18n::tr("menu.view.graph"), true, ! config.getEngineSettings().listView);
       menu.addItem(menuViewList, host::i18n::tr("menu.view.list"), true, config.getEngineSettings().listView);
       menu.addSeparator();
       const bool consoleVisible = consoleWindow != nullptr && consoleWindow->isVisible();
       menu.addItem(menuViewConsole, host::i18n::tr("menu.view.console"), true, consoleVisible);
       const bool chainVisible = chainPresetWindow != nullptr && chainPresetWindow->isVisible();
       menu.addItem(menuViewChainPresets, host::i18n::tr("menu.view.chainPresets"), true, chainVisible);
   }
    else if (menuIndex == 3)
    {
        menu.addItem(menuHelpShow, host::i18n::tr("menu.help.show"));
    }

    return menu;
}

void MainWindow::menuItemSelected(int menuItemID, int)
{
    switch (menuItemID)
    {
        case menuOpen:      loadProject(); break;
        case menuSave:      saveProject(); break;
        case menuNewEmpty:  initialiseGraph(); break;
        case menuPreferences: openPreferences(); break;
        case menuRescan:
            if (pluginScanner)
                pluginScanner->scanAsync();
            break;
        case menuViewGraph: setListView(false); break;
        case menuViewList:  setListView(true); break;
        case menuExit:      exitApplication(); break;
        case menuHelpShow:  showHelpDialog(); break;
       case menuViewConsole: toggleConsoleWindow(); break;
       case menuViewChainPresets: toggleChainPresetPanel(); break;
       default:
            break;
    }
}

void MainWindow::minimiseToTray()
{
    hiddenToTray = true;
    setVisible(false);
}

void MainWindow::restoreFromTray()
{
    hiddenToTray = false;
    setVisible(true);
    setMinimised(false);
    toFront(true);
    graphView.grabKeyboardFocus();
}

void MainWindow::toggleVisibilityFromTray()
{
    if (hiddenToTray || ! isVisible())
        restoreFromTray();
    else
        minimiseToTray();
}

void MainWindow::showSettingsFromTray()
{
    restoreFromTray();
    openPreferences();
}

void MainWindow::exitApplication()
{
    if (auto* app = juce::JUCEApplication::getInstance())
        app->systemRequestedQuit();
}

void MainWindow::loadConfiguration()
{
    configDirectory = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("VSTHost");
    if (! configDirectory.isDirectory())
        configDirectory.createDirectory();

    configFile = configDirectory.getChildFile("config.json");
    pluginCacheFile = configDirectory.getChildFile("plugin-cache.json");
    lastSessionFile = configDirectory.getChildFile("last-session.json");

    const bool loaded = config.load(configFile);
    bool needsSave = ! loaded;

    if (config.getPluginDirectories().empty())
    {
        config.setPluginDirectories(getDefaultPluginDirectories());
        needsSave = true;
    }

    auto settings = config.getEngineSettings();
    if (settings.sampleRate <= 0.0 || settings.blockSize <= 0)
    {
        auto current = deviceEngine.getEngineConfig();
        settings.sampleRate = current.sampleRate;
        settings.blockSize = current.blockSize;
        config.setEngineSettings(settings);
        needsSave = true;
    }

    host::audio::EngineConfig engineCfg;
    engineCfg.sampleRate = settings.sampleRate;
    engineCfg.blockSize = settings.blockSize;
    engineCfg.resamplerQuality = settings.resamplerQuality;
    engineCfg.pdcEnabled = settings.pdcEnabled;
    deviceEngine.setEngineConfig(engineCfg);
    host::plugin::gPluginAsyncBlocks.store(settings.pluginAsyncBlocks);
    host::plugin::gPluginMaxSampleRate.store(settings.pluginMaxSampleRate);

    if (pluginScanner)
    {
        pluginScanner->setSearchPaths(config.getPluginDirectories());
        pluginScanner->loadCache(pluginCacheFile);
    }

    auto languageCode = config.getLanguage();
    if (languageCode.isEmpty())
        languageCode = "en";

    auto languageDir = configDirectory.getChildFile("i18n");
    if (languageDir.isDirectory())
    {
        host::i18n::manager().loadOverridesFromFile(languageDir.getChildFile("en.json"));
        host::i18n::manager().loadOverridesFromFile(languageDir.getChildFile(languageCode + ".json"));
    }

    host::i18n::manager().setLanguage(languageCode);

    if (needsSave)
        saveConfiguration();
}

void MainWindow::saveConfiguration()
{
    if (! configDirectory.isDirectory())
        configDirectory.createDirectory();

    auto engineCfg = deviceEngine.getEngineConfig();
    // Preserve resampler quality / PDC by merging into the existing settings
    // rather than overwriting the whole aggregate (which would reset the
    // fields not carried by EngineConfig).
    auto engineSettings = config.getEngineSettings();
    if (! voicemeeterActive()) // in Voicemeeter mode the engine follows Voicemeeter's format; keep the configured one
    {
        engineSettings.sampleRate = engineCfg.sampleRate;
        engineSettings.blockSize = engineCfg.blockSize;
    }
    config.setEngineSettings(engineSettings);

    // Persist the full audio device setup (driver, input/output device, sample
    // rate, buffer size, active channel masks) so the user's choices survive a
    // restart. This is what makes a saved input device actually come back.
    if (auto state = deviceManager.createStateXml())
        config.setAudioDeviceState(state->toString());

    if (pluginScanner)
    {
        std::vector<juce::File> paths;
        const auto& scannerPaths = pluginScanner->getSearchPaths();
        paths.reserve(static_cast<size_t>(scannerPaths.size()));
        for (auto& path : scannerPaths)
            paths.push_back(path);
        config.setPluginDirectories(paths);
    }

    config.setLanguage(host::i18n::manager().getLanguage());

    config.save(configFile);
}

std::vector<juce::File> MainWindow::getDefaultPluginDirectories() const
{
    std::vector<juce::File> defaults;
#if JUCE_MAC
    defaults.emplace_back("/Library/Audio/Plug-Ins/VST3");
    defaults.emplace_back(juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile("Library/Audio/Plug-Ins/VST3"));
#elif JUCE_WINDOWS
    defaults.emplace_back("C:/Program Files/Common Files/VST3");
    defaults.emplace_back("C:/Program Files (x86)/Common Files/VST3");
    defaults.emplace_back("C:/Program Files/Steinberg/VstPlugins");
#else
    defaults.emplace_back(juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile(".vst3"));
    defaults.emplace_back("/usr/lib/vst3");
    defaults.emplace_back("/usr/local/lib/vst3");
#endif
    return defaults;
}

juce::File MainWindow::laneSessionFile(int strip) const
{
    return configDirectory.getChildFile("session-strip" + juce::String(strip + 1) + ".json");
}

void MainWindow::applyVoicemeeterFormat(double sampleRate, int frameSize)
{
    if (! voicemeeterActive())
        return;

    // Follow Voicemeeter's format exactly: same rate and block size means the
    // engines take their direct path (no resampling FIFOs, no added latency).
    for (auto& lane : vmLanes_)
    {
        auto cfg = lane->engine->getEngineConfig();
        cfg.sampleRate = sampleRate;
        cfg.blockSize = frameSize;
        lane->engine->setEngineConfig(cfg);

        host::audio::DeviceInfo info;
        info.sampleRate = sampleRate;
        info.blockSize = frameSize;
        info.inputChannels = 2;
        info.outputChannels = 2;
        lane->engine->setDeviceInfo(info);

        try
        {
            lane->graph->setEngineFormat(sampleRate, frameSize);
            lane->graph->prepare();
        }
        catch (const std::exception& e)
        {
            juce::Logger::writeToLog("Voicemeeter: graph prepare failed: " + juce::String(e.what()));
            return;
        }
    }

    voicemeeter_->setReady(sampleRate, frameSize);
}

void MainWindow::showLaneInEditor(int strip)
{
    for (auto& lane : vmLanes_)
    {
        if (lane->strip != strip)
            continue;

        editLaneStrip_ = strip;
        graphEngine = lane->graph;
        graphView.setGraph(graphEngine);
        graphView.refreshGraph(false);
        listView.setGraph(graphEngine);
            menuItemsChanged();
        updateLatencyReadout();
        return;
    }
}

void MainWindow::setVoicemeeterMode(bool enable)
{
    if (enable == voicemeeterActive())
        return;

    auto settings = config.getEngineSettings();

    if (enable)
    {
        // The audio device is closed: Voicemeeter delivers (and takes back) the
        // audio itself, so the host must not also run on a device.
        deviceManager.removeAudioCallback(&deviceEngine);
        deviceManager.closeAudioDevice();

        // Lane 0 is the primary strip and uses the main graph/engine; every extra
        // strip gets its own engine and graph (restored from its session file).
        vmLanes_.clear();
        auto primary = std::make_unique<VmLane>();
        primary->strip = settings.voicemeeterStrip;
        primary->graph = primaryGraph_;
        primary->engine = &deviceEngine;
        primary->sessionFile = lastSessionFile;
        primary->lastSavedJson = lastSavedSessionJson_;
        vmLanes_.push_back(std::move(primary));

        for (int strip = 0; strip < 5; ++strip)
        {
            if (strip == settings.voicemeeterStrip || (settings.voicemeeterExtraStrips & (1 << strip)) == 0)
                continue;

            auto lane = std::make_unique<VmLane>();
            lane->strip = strip;
            lane->graph = std::make_shared<host::graph::GraphEngine>();
            lane->ownEngine = std::make_unique<host::audio::DeviceEngine>();
            lane->engine = lane->ownEngine.get();
            lane->sessionFile = laneSessionFile(strip);

            host::persist::Project saved;
            if (lane->sessionFile.existsAsFile() && saved.load(lane->sessionFile))
            {
                setLoadingStatus(host::i18n::tr("status.loadingStrip").replace("%1", juce::String(strip + 1)));
                rebuildGraphFromProject(saved, lane->graph);
                setLoadingStatus({});
            }
            else
            {
                const auto in = lane->graph->addNode(std::make_unique<host::graph::nodes::AudioInNode>());
                const auto out = lane->graph->addNode(std::make_unique<host::graph::nodes::AudioOutNode>());
                lane->graph->setIO(in, out);
                lane->graph->connect(in, out);
            }
            lane->engine->setGraph(lane->graph);
            vmLanes_.push_back(std::move(lane));
        }

        voicemeeter_ = std::make_unique<host::audio::VoicemeeterBridge>();
        voicemeeter_->setBufferFrames(settings.voicemeeterBufferFrames);
        voicemeeter_->onFormat = [this](double rate, int frame) { applyVoicemeeterFormat(rate, frame); };

        std::vector<host::audio::VoicemeeterBridge::Lane> bridgeLanes;
        for (auto& lane : vmLanes_)
            bridgeLanes.push_back({ lane->strip, lane->engine });

        const auto error = voicemeeter_->start(bridgeLanes);
        if (error.isNotEmpty())
        {
            voicemeeter_.reset();
            vmLanes_.clear();
            deviceManager.restartLastAudioDevice();
            deviceManager.addAudioCallback(&deviceEngine);

            settings.voicemeeterEnabled = false;
            config.setEngineSettings(settings);
            saveConfiguration();
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                                   host::i18n::tr("error.voicemeeter.title"), error);
            return;
        }

        editLaneStrip_ = settings.voicemeeterStrip;
        settings.voicemeeterEnabled = true;
    }
    else
    {
        // Persist every strip's graph while the lanes still exist.
        saveLastSession();

        voicemeeter_.reset(); // stops the callback and unregisters from Voicemeeter

        // The editor goes back to the primary graph; extra lanes are dropped.
        graphEngine = primaryGraph_;
        graphView.setGraph(graphEngine);
        graphView.refreshGraph(false);
        listView.setGraph(graphEngine);
            lastSavedSessionJson_ = vmLanes_.empty() ? lastSavedSessionJson_ : vmLanes_.front()->lastSavedJson;
        vmLanes_.clear();

        // Back to the configured engine format and the audio device.
        host::audio::EngineConfig cfg = deviceEngine.getEngineConfig();
        cfg.sampleRate = settings.sampleRate;
        cfg.blockSize = settings.blockSize;
        deviceEngine.setEngineConfig(cfg);

        deviceManager.restartLastAudioDevice();
        deviceManager.addAudioCallback(&deviceEngine);
        settings.voicemeeterEnabled = false;
    }

    config.setEngineSettings(settings);
    saveConfiguration();
    menuItemsChanged();
    updateLatencyReadout();
}

void MainWindow::setLoadingStatus(const juce::String& text)
{
    juce::Component::SafePointer<MainWindow> safeThis(this);
    const auto apply = [safeThis, text]
    {
        if (safeThis == nullptr)
            return;
        safeThis->statusText_ = text;
        safeThis->refreshTitle();
    };

    if (juce::MessageManager::getInstance()->isThisTheMessageThread())
        apply();
    else
        juce::MessageManager::callAsync(apply);
}

void MainWindow::refreshTitle()
{
    auto title = host::i18n::tr("app.title");
    if (latencyText_.isNotEmpty())
        title << "  [" << latencyText_ << "]";
    if (statusText_.isNotEmpty())
        title << " - " << statusText_;
    setName(title);
}

// Estimated round-trip latency added by this host: the plug-in chain (as the
// plug-ins report it), the device buffers, and - only when device and engine
// rates/blocks differ - the resampler FIFOs. Shown in the title bar.
void MainWindow::updateLatencyReadout()
{
    if (voicemeeterActive() && graphEngine)
    {
        const double rate = juce::jmax(1.0, voicemeeter_->sampleRate());
        const double graphMs = 1000.0 * graphEngine->getLatencySamples() / rate;
        const double frameMs = 1000.0 * voicemeeter_->frameSize() / rate;
        // Processing time per callback vs. the frame time. Going over the frame
        // time makes Voicemeeter itself stutter, since the callback runs on its
        // audio thread.
        double avgMs = 0.0, maxMs = 0.0;
        unsigned over = 0, glitches = 0;
        for (size_t i = 0; i < voicemeeter_->numLanes(); ++i)
        {
            const auto stats = voicemeeter_->takeStats(i);
            avgMs += stats.avgUs / 1000.0;
            maxMs = juce::jmax(maxMs, stats.maxUs / 1000.0);
            over += stats.overBudget;
            glitches += stats.underruns;
        }
        const double bufferMs = frameMs * voicemeeter_->bufferFrames();
        latencyText_ = "Voicemeeter: +" + juce::String(juce::roundToInt(graphMs + frameMs + bufferMs)) + " ms (plug-ins "
                       + juce::String(juce::roundToInt(graphMs)) + " + frame " + juce::String(juce::roundToInt(frameMs))
                       + (bufferMs > 0.0 ? " + buffer " + juce::String(juce::roundToInt(bufferMs)) : juce::String())
                       + ") | DSP " + juce::String(avgMs, 1) + "/" + juce::String(frameMs, 1) + " ms, max "
                       + juce::String(maxMs, 1)
                       + (glitches > 0 ? ", GLITCH " + juce::String(static_cast<int>(glitches))
                                       : (over > 0 && voicemeeter_->bufferFrames() == 0 ? ", OVER " + juce::String(static_cast<int>(over)) : juce::String()));
        refreshTitle();
        return;
    }

    auto* device = deviceManager.getCurrentAudioDevice();
    if (device == nullptr || ! graphEngine)
    {
        latencyText_ = {};
        refreshTitle();
        return;
    }

    const auto cfg = deviceEngine.getEngineConfig();
    const double deviceRate = juce::jmax(1.0, device->getCurrentSampleRate());
    const double graphMs = 1000.0 * graphEngine->getLatencySamples() / juce::jmax(1.0, cfg.sampleRate);
    const double deviceMs = 1000.0 * (device->getInputLatencyInSamples() + device->getOutputLatencyInSamples()
                                      + device->getCurrentBufferSizeSamples()) / deviceRate;
    const bool direct = std::abs(deviceRate - cfg.sampleRate) < 0.5 && device->getCurrentBufferSizeSamples() == cfg.blockSize;
    const double fifoMs = direct ? 0.0 : 2000.0 * cfg.blockSize / juce::jmax(1.0, cfg.sampleRate);

    latencyText_ = juce::String(juce::roundToInt(graphMs + deviceMs + fifoMs)) + " ms ("
                   + "plug-ins " + juce::String(juce::roundToInt(graphMs)) + " + device " + juce::String(juce::roundToInt(deviceMs))
                   + (direct ? "" : " + resampling " + juce::String(juce::roundToInt(fifoMs))) + ")";
    refreshTitle();
}

void MainWindow::refreshTranslations()
{
    refreshTitle();
    if (trayIcon)
        trayIcon->setIconTooltip(host::i18n::tr("app.title"));
    if (consoleWindow)
        consoleWindow->setName(host::i18n::tr("console.title"));

    menuItemsChanged();
    pluginBrowser.refreshTranslations();
    pluginBrowser.repaint();
    graphView.repaint();
}

void MainWindow::showHelpDialog()
{
    juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::InfoIcon,
                                           host::i18n::tr("help.title"),
                                           host::i18n::tr("help.content"));
}

void MainWindow::toggleConsoleWindow()
{
    if (consoleWindow != nullptr && consoleWindow->isVisible())
    {
        consoleWindow->setVisible(false);
        menuItemsChanged();
        return;
    }

    showConsoleWindow();
    menuItemsChanged();
}

void MainWindow::showConsoleWindow()
{
    if (consoleWindow == nullptr)
    {
        consoleWindow = std::make_unique<host::gui::ConsoleWindow>();
        consoleWindow->setOnHide([this]()
        {
            menuItemsChanged();
        });
        consoleWindow->centreWithSize(consoleWindow->getWidth(), consoleWindow->getHeight());
    }

    if (! consoleWindow->isVisible())
        consoleWindow->setVisible(true);

    consoleWindow->toFront(true);
}

void MainWindow::toggleChainPresetPanel()
{
    if (chainPresetWindow != nullptr && chainPresetWindow->isVisible())
    {
        chainPresetWindow->setVisible(false);
        menuItemsChanged();
        return;
    }

    if (chainPresetWindow == nullptr)
    {
        const auto presetDir = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory)
                                    .getChildFile("VST Host")
                                    .getChildFile("Chain Presets");

        chainPresetPanel = std::make_unique<host::gui::ChainPresetPanel>(graphEngine, presetDir, [this]()
        {
            updateChainPresetPanel();
        });

        chainPresetWindow = std::make_unique<CloseableDocumentWindow>(host::i18n::tr("chainPreset.windowTitle"),
                                                                      juce::Colours::darkgrey,
                                                                      juce::DocumentWindow::closeButton,
                                                                      [this]()
                                                                      {
                                                                          if (chainPresetWindow)
                                                                              chainPresetWindow->setVisible(false);
                                                                          menuItemsChanged();
                                                                      });
        chainPresetWindow->setUsingNativeTitleBar(true);
        chainPresetWindow->setContentOwned(chainPresetPanel.release(), true);
        chainPresetWindow->setResizable(true, false);
        chainPresetWindow->centreWithSize(320, 420);
    }

    if (! chainPresetWindow->isVisible())
        chainPresetWindow->setVisible(true);

    updateChainPresetPanel();
    chainPresetWindow->toFront(true);
    menuItemsChanged();
}

void MainWindow::updateChainPresetPanel()
{
    if (chainPresetWindow != nullptr)
    {
        if (auto* content = dynamic_cast<host::gui::ChainPresetPanel*>(chainPresetWindow->getContentComponent()))
            content->refresh();
    }
}

void MainWindow::openPluginSettings(host::graph::GraphEngine::NodeId id)
{
    if (id.isNull() || ! graphEngine)
        return;

   auto node = graphEngine->getNode(id);
   auto* vstNode = dynamic_cast<host::graph::nodes::VstFxNode*>(node.get());
   if (vstNode == nullptr)
   {
       // Built-in effect node: show a generic parameter panel built from
       // the node's exposed parameters. This lets the user tweak EQ bands,
       // compressor thresholds, reverb mix, etc. without a full editor.
       if (! node)
           return;

       auto params = node->getParameters();
       if (params.empty())
           return;

       struct EffectParameterPanel : public juce::Component, private juce::Timer
       {
           EffectParameterPanel(std::shared_ptr<host::graph::Node> nodeIn,
                                std::vector<host::graph::NodeParameter> paramsIn)
               : node(std::move(nodeIn)), params(std::move(paramsIn))
           {
               const int rowHeight = 32;
               const int labelWidth = 140;
               const int padding = 12;

               int y = padding;

               bypassToggle.setButtonText(host::i18n::tr("effect.bypass"));
               bypassToggle.setColour(juce::ToggleButton::textColourId, juce::Colours::whitesmoke);
               bypassToggle.setToggleState(node->isBypassed(), juce::dontSendNotification);
               bypassToggle.onClick = [this] { node->setBypassed(bypassToggle.getToggleState()); };
               addAndMakeVisible(bypassToggle);
               bypassToggle.setBounds(padding, y, 120, rowHeight);

               if (auto* np = dynamic_cast<host::graph::nodes::NoiseProfileNode*>(node.get()))
               {
                   noiseNode = np;
                   learnButton.onClick = [this]
                   {
                       noiseNode->setLearning(! noiseNode->isLearning());
                       updateLearnUi();
                   };
                   addAndMakeVisible(learnButton);
                   learnButton.setBounds(padding + labelWidth + 4, y + 2, 140, rowHeight - 4);

                   statusLabel.setColour(juce::Label::textColourId, juce::Colours::lightgrey);
                   addAndMakeVisible(statusLabel);
                   y += rowHeight + 4;
                   statusLabel.setBounds(padding, y, labelWidth + 4 + 320 + 80, rowHeight);
                   updateLearnUi();
                   startTimerHz(5);
               }
               y += rowHeight + 4;

               sliders.reserve(params.size());
               labels.reserve(params.size());
               for (auto& p : params)
               {
                   auto* label = new juce::Label({}, p.displayName);
                   label->setJustificationType(juce::Justification::centredLeft);
                   label->setColour(juce::Label::textColourId, juce::Colours::whitesmoke);
                   addAndMakeVisible(label);
                   label->setBounds(padding, y, labelWidth, rowHeight);

                   auto* slider = new juce::Slider(juce::Slider::LinearHorizontal, juce::Slider::TextBoxRight);
                   slider->setRange(p.min, p.max, p.step > 0.0 ? p.step : 0.01);
                   slider->setValue(p.value, juce::dontSendNotification);
                   slider->setTextBoxStyle(juce::Slider::TextBoxRight, false, 80, rowHeight - 4);
                   addAndMakeVisible(slider);
                   slider->setBounds(padding + labelWidth + 4, y, 320, rowHeight);

                   slider->onValueChange = [this, idx = sliders.size()]() mutable
                   {
                      if (idx < params.size() && sliders[idx])
                      {
                          params[idx].value = sliders[idx]->getValue();
                          // Live UI edits go through the lock-free queue so the
                          // audio thread applies them at the next block boundary
                          // rather than racing on the atomics mid-block.
                          if (node)
                              node->requestParameterChange(params[idx].id, params[idx].value);
                      }
                   };

                   labels.emplace_back(label);
                   sliders.emplace_back(slider);
                   y += rowHeight + 4;
               }

               setSize(padding * 2 + labelWidth + 4 + 320 + 80, y + padding);
           }

           ~EffectParameterPanel() override { stopTimer(); }

           void paint(juce::Graphics& g) override { g.fillAll(juce::Colours::darkgrey.darker(0.4f)); }

           void timerCallback() override { updateLearnUi(); }

           void updateLearnUi()
           {
               if (noiseNode == nullptr)
                   return;
               const bool learning = noiseNode->isLearning();
               learnButton.setButtonText(host::i18n::tr(learning ? "effect.learn.stop" : "effect.learn.start"));
               statusLabel.setText(host::i18n::tr(learning ? "effect.learn.active"
                                                           : (noiseNode->hasProfile() ? "effect.learn.ready" : "effect.learn.none")),
                                   juce::dontSendNotification);
           }

           juce::ToggleButton bypassToggle;
           juce::TextButton learnButton;
           juce::Label statusLabel;
           host::graph::nodes::NoiseProfileNode* noiseNode { nullptr };
           std::shared_ptr<host::graph::Node> node;
           std::vector<host::graph::NodeParameter> params;
           std::vector<std::unique_ptr<juce::Label>> labels;
           std::vector<std::unique_ptr<juce::Slider>> sliders;
       };

       auto panel = std::make_unique<EffectParameterPanel>(node, std::move(params));

       juce::DialogWindow::LaunchOptions options;
       options.content.setOwned(panel.release());
       options.dialogTitle = juce::String(node->name());
       options.componentToCentreAround = this;
       options.useNativeTitleBar = true;
       options.escapeKeyTriggersCloseButton = true;
       options.resizable = false;
       options.dialogBackgroundColour = juce::Colours::darkgrey.darker(0.6f);
       options.launchAsync();
       return;
   }

    if (auto* plugin = vstNode->plugin())
    {
        // Opening a plug-in editor is where plug-ins most often crash: write the
        // session first so nothing configured so far is lost.
        saveLastSession();

        if (plugin->hasEditor())
        {
            // If an editor window for this node is already open, just bring it
            // to the front instead of opening a second one (which previously
            // leaked the first and could crash on close).
            const auto existingIt = openPluginWindows.find(id);
            if (existingIt != openPluginWindows.end())
            {
                if (auto* existing = existingIt->second.getComponent())
                {
                    existing->toFront(true);
                    return;
                }
                openPluginWindows.erase(existingIt);
            }

            if (auto editor = plugin->createEditorComponent())
            {
                // Use a DocumentWindow with resizeToFitWhenContentChanges =
                // true, like the reference host. The editor component is the
                // size authority and the window follows it - no host<->plugin
                // resize loop, so editors stop shrinking on focus loss and
                // stop clipping async resizes on open.
                const bool editorResizable = plugin->isEditorResizable();
                // Pass the graph + node id so the editor window auto-closes if
                // the plugin node is removed from the graph while the editor
                // is still open. This prevents use-after-free crashes when the
                // node is deleted out from under the open editor.
                const auto formatTag = (vstNode->pluginInfo() && vstNode->pluginInfo()->format == host::plugin::PluginFormat::VST2)
                                           ? juce::String(" (VST2)") : juce::String(" (VST3)");
                auto* window = new host::gui::PluginEditorWindow(juce::String(vstNode->name()) + formatTag,
                                                                  std::move(editor),
                                                                  editorResizable,
                                                                  graphEngine,
                                                                  id);
                openPluginWindows[id] = juce::Component::SafePointer<juce::Component>(window);
                return;
            }
        }

        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("plugin.settings.editorUnavailable.title"),
                                               host::i18n::tr("plugin.settings.editorUnavailable.message"));
    }

    auto settingsComponent = std::make_unique<host::gui::PluginSettingsComponent>(graphEngine,
                                                                                  id,
                                                                                  [this]()
                                                                                  {
                                                                                      refreshViews(true);
                                                                                  });

    // If the plugin-settings dialog for this exact node is already open,
    // surface it instead of opening a second copy.
    if (openPluginSettingsNodeId == id && openPluginSettingsDialog != nullptr)
    {
        openPluginSettingsDialog->toFront(true);
        return;
    }

    auto* settingsComponentPtr = settingsComponent.get();
    // The component sizes itself in its constructor; respect that and only
    // clamp to a sane minimum so tiny content does not collapse the dialog.
    const int contentWidth = juce::jmax(settingsComponentPtr->getWidth(), kPluginSettingsMinWidth);
    const int contentHeight = juce::jmax(settingsComponentPtr->getHeight(), kPluginSettingsMinHeight);
    if (settingsComponentPtr->getWidth() != contentWidth || settingsComponentPtr->getHeight() != contentHeight)
        settingsComponentPtr->setSize(contentWidth, contentHeight);

    juce::DialogWindow::LaunchOptions options;
    options.content.setOwned(settingsComponent.release());
    options.dialogTitle = host::i18n::tr("plugin.settings.title");
    options.componentToCentreAround = this;
    options.useNativeTitleBar = true;
    options.resizable = true;
    options.useBottomRightCornerResizer = true;
    options.escapeKeyTriggersCloseButton = true;
    options.dialogBackgroundColour = juce::Colours::darkgrey.darker(0.6f);

    if (auto* dialog = options.launchAsync())
    {
        openPluginSettingsDialog = juce::Component::SafePointer<juce::DialogWindow>(dialog);
        openPluginSettingsNodeId = id;
        // Force the dialog window to wrap the content component exactly,
        // otherwise launchAsync may open at a stale/default size and clip it.
        if (auto* content = dialog->getContentComponent())
        {
            const auto contentBorder = dialog->getContentComponentBorder();
            const auto windowBorder = dialog->getBorderThickness();
            const int targetWidth = content->getWidth() + contentBorder.getLeftAndRight() + windowBorder.getLeftAndRight();
            const int targetHeight = content->getHeight() + contentBorder.getTopAndBottom() + windowBorder.getTopAndBottom();
            const auto bounds = dialog->getBounds();
            dialog->setBounds(bounds.withSizeKeepingCentre(targetWidth, targetHeight));
        }
        dialog->setResizeLimits(kPluginSettingsMinWidth, kPluginSettingsMinHeight,
                                kPluginSettingsMaxWidth, kPluginSettingsMaxHeight);
    }
}

void MainWindow::changeListenerCallback(juce::ChangeBroadcaster* source)
{
    if (source == &host::i18n::manager())
        refreshTranslations();
}

host::gui::VoicemeeterHooks MainWindow::makeVoicemeeterHooks()
{
    juce::Component::SafePointer<MainWindow> safe(this);
    host::gui::VoicemeeterHooks hooks;
    hooks.isActive = [safe] { return safe != nullptr && safe->voicemeeterActive(); };
    hooks.setEnabled = [safe](bool on) { if (safe != nullptr) safe->setVoicemeeterMode(on); };
    hooks.stripsChanged = [safe]
    {
        if (safe == nullptr)
            return;
        if (safe->voicemeeterActive())
        {
            safe->setVoicemeeterMode(false); // restart with the new set of lanes
            safe->setVoicemeeterMode(true);
        }
        else
        {
            safe->saveConfiguration();
        }
    };
    hooks.laneStrips = [safe]
    {
        std::vector<int> strips;
        if (safe != nullptr)
            for (const auto& lane : safe->vmLanes_)
                strips.push_back(lane->strip);
        return strips;
    };
    hooks.editStrip = [safe] { return safe != nullptr ? safe->editLaneStrip_ : 0; };
    hooks.showLane = [safe] (int strip) { if (safe != nullptr) safe->showLaneInEditor(strip); };
    return hooks;
}

void MainWindow::openPreferences()
{
    juce::DialogWindow::LaunchOptions options;
    options.content.setOwned(new host::gui::PreferencesComponent(deviceEngine,
                                                                 pluginScanner,
                                                                 deviceManager,
                                                                 config,
                                                                 [this](const host::persist::Config&)
                                                                 {
                                                                     saveConfiguration();
                                                                 },
                                                                 makeVoicemeeterHooks()));
    options.dialogTitle = host::i18n::tr("dialog.preferences.title");
    options.componentToCentreAround = this;
    options.useNativeTitleBar = true;
    options.resizable = true;
    // launchAsync (rather than runModal) lets JUCE own the dialog lifetime, so
    // the PreferencesComponent is destroyed only after the dialog fully closes
    // and no device-manager change callback can race with teardown.
    options.launchAsync();
}
