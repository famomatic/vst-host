#pragma once

#include <juce_gui_extra/juce_gui_extra.h>

#include "audio/DeviceEngine.h"
#include "audio/VoicemeeterBridge.h"
#include "graph/GraphEngine.h"
#include "gui/GraphView.h"
#include "gui/ListView.h"
#include "gui/PluginBrowser.h"
#include "gui/ChainPresetPanel.h"
#include "gui/Preferences.h"
#include "host/PluginScanner.h"
#include "persist/Config.h"
#include "persist/Project.h"

#include <atomic>
#include <thread>
#include <mutex>

namespace host::gui
{
class ConsoleWindow;
}

class MainWindow : public juce::DocumentWindow,
                   private juce::MenuBarModel,
                   private juce::ChangeListener
{
public:
    MainWindow();
    ~MainWindow() override;

    void closeButtonPressed() override;
    void resized() override;

private:
    class TrayIcon;
    friend class TrayIcon;

    juce::StringArray getMenuBarNames() override;
    juce::PopupMenu getMenuForIndex(int menuIndex, const juce::String& menuName) override;
    void menuItemSelected(int menuItemID, int topLevelMenuIndex) override;

    void initialiseGraph();
    void openPreferences();
    host::gui::VoicemeeterHooks makeVoicemeeterHooks();
    void loadProject();
    void saveProject();
    void rebuildGraphFromProject(const host::persist::Project& project,
                                 std::shared_ptr<host::graph::GraphEngine> targetGraph = nullptr);
    void addPluginToGraph(const host::plugin::PluginInfo& info);
    void addBuiltinNodeToGraph(const std::string& typeId);
    void minimiseToTray();
    void toggleChainPresetPanel();
    void updateChainPresetPanel();
    void restoreFromTray();
    void toggleVisibilityFromTray();
    void showSettingsFromTray();
    void exitApplication();
    void loadConfiguration();
    void saveConfiguration();
    bool loadStartupGraph();
    bool loadProjectFromFile(const juce::File& file);
    void saveLastSession();
    void backupSessionFile(const juce::File& file);
    void saveSessionFile(const std::shared_ptr<host::graph::GraphEngine>& graph, const juce::File& file, juce::String& lastSavedJson);
    std::vector<juce::File> getDefaultPluginDirectories() const;
    void refreshTranslations();
    void showHelpDialog();
    void openPluginSettings(host::graph::GraphEngine::NodeId id);
    // Shows what the host is busy with in the title bar (empty text restores it).
    // Plugin instantiation runs on the message thread and can take many seconds.
    void setLoadingStatus(const juce::String& text);
    void refreshTitle();
    // Voicemeeter callback mode: the host runs as an input insert inside
    // Voicemeeter instead of using an audio device (and a virtual cable).
    void setVoicemeeterMode(bool enable);
    // Graph view (advanced routing) or list view (simple serial chain).
    void setListView(bool useList);
    // Refresh both editors after the graph changed.
    void refreshViews(bool preservePositions);
    void layoutRightPanel();
    void showLaneInEditor(int strip);
    [[nodiscard]] juce::File laneSessionFile(int strip) const;
    void applyVoicemeeterFormat(double sampleRate, int frameSize);
    [[nodiscard]] bool voicemeeterActive() const noexcept { return voicemeeter_ != nullptr && voicemeeter_->isRunning(); }
    void updateLatencyReadout();
    void changeListenerCallback(juce::ChangeBroadcaster* source) override;
    void toggleConsoleWindow();
    void showConsoleWindow();

    std::shared_ptr<host::graph::GraphEngine> graphEngine;
    std::shared_ptr<host::plugin::PluginScanner> pluginScanner;
    host::audio::DeviceEngine deviceEngine;
    juce::AudioDeviceManager deviceManager;
    host::persist::Config config;

    std::unique_ptr<juce::MenuBarComponent> menuBar;
    host::gui::GraphView graphView;
    host::gui::ListView listView;
    host::gui::PluginBrowser pluginBrowser;
    juce::StretchableLayoutManager layoutManager;
    juce::StretchableLayoutResizerBar resizerBar { &layoutManager, 1, true };
    juce::Component leftPanel;
    juce::Component rightPanel;
    std::unique_ptr<juce::DocumentWindow> chainPresetWindow;
    std::unique_ptr<host::gui::ChainPresetPanel> chainPresetPanel;
    std::unique_ptr<TrayIcon> trayIcon;
    std::unique_ptr<host::gui::ConsoleWindow> consoleWindow;
    bool hiddenToTray { false };
    // Track open per-node plugin windows so a second open request brings the
    // existing window to the front instead of spawning a duplicate. Stored as
    // SafePointers because the windows self-delete (closeButtonPressed ->
    // delete this).
    std::unordered_map<juce::Uuid, juce::Component::SafePointer<juce::Component>> openPluginWindows;
    juce::Component::SafePointer<juce::DialogWindow> openPluginSettingsDialog;
    host::graph::GraphEngine::NodeId openPluginSettingsNodeId;
    juce::File configDirectory;
    juce::File configFile;
    juce::File pluginCacheFile;
    juce::File lastSessionFile;

    // Background session/preset load thread. Owned so the destructor can join
    // it before tearing down graphEngine/deviceEngine/graphView, preventing
    // use-after-free if the user quits during a slow plugin-load.
    std::thread sessionLoadThread_;
    // Serialises rebuildGraphFromProject so a background startup load and a
    // user-triggered Open Project cannot interleave their clear/add/connect
    // sequences and corrupt the graph.
    std::mutex graphRebuildMutex_;

    // Session safety. The session file is only written once the startup
    // restore has finished, and never when that restore failed to read the
    // file, so a half-loaded graph cannot overwrite a good session.
    std::atomic<bool> sessionRestoreFinished_ { false };
    std::atomic<bool> sessionLoadFailed_ { false };
    juce::String lastSavedSessionJson_;

    std::unique_ptr<host::audio::VoicemeeterBridge> voicemeeter_;

    // One processing lane per Voicemeeter strip: its own graph (plug-ins are
    // stateful) and engine. Lane 0 is the primary strip and reuses graphEngine /
    // deviceEngine; the graph shown in the editor (graphEngine) is switchable.
    struct VmLane
    {
        int strip = 0;
        std::shared_ptr<host::graph::GraphEngine> graph;
        std::unique_ptr<host::audio::DeviceEngine> ownEngine; // null for the primary lane
        host::audio::DeviceEngine* engine = nullptr;
        juce::File sessionFile;
        juce::String lastSavedJson;
    };
    std::vector<std::unique_ptr<VmLane>> vmLanes_;
    int editLaneStrip_ { 0 };
    std::shared_ptr<host::graph::GraphEngine> primaryGraph_;
    std::unordered_map<std::string, juce::int64> backupTimes_;

    class AutosaveTimer;
    std::unique_ptr<AutosaveTimer> autosaveTimer_;
    class LatencyTimer;
    std::unique_ptr<LatencyTimer> latencyTimer_;
    juce::String statusText_, latencyText_;
};
