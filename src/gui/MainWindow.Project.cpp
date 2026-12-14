#include "gui/MainWindow.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <thread>

#include "graph/Nodes/AudioIn.h"
#include "graph/Nodes/AudioOut.h"
#include "graph/Nodes/VstFx.h"
#include "graph/NodeFactory.h"
#include "persist/Project.h"
#include "util/Localization.h"

bool MainWindow::loadStartupGraph()
{
    // Establish a basic input -> output graph immediately so audio flows the
    // moment the device callback starts. Session/preset restore loads plugins
    // synchronously and can take many seconds (plugin instantiation is slow);
    // without this baseline graph the user hears silence for the entire load
    // and the JUCE device "Test" button also appears dead because DeviceEngine
    // keeps clearing the output while the graph is empty.
    initialiseGraph();

    // Decide which file (if any) to restore. The actual restore runs on a
    // background thread so the message thread - and therefore the already-live
    // audio graph - keeps running while plugins instantiate.
    juce::File fileToLoad;
    bool isPreset = false;

    const auto preset = config.getDefaultPreset();
    if (preset.getFullPathName().isNotEmpty())
    {
        if (preset.existsAsFile())
        {
            fileToLoad = preset;
            isPreset = true;
        }
        else
        {
            juce::Logger::writeToLog("Default preset not found: " + preset.getFullPathName());
        }
    }

    if (fileToLoad == juce::File() && lastSessionFile.existsAsFile())
        fileToLoad = lastSessionFile;

    if (fileToLoad == juce::File())
    {
        sessionRestoreFinished_.store(true);
        return true; // baseline graph is running; nothing else to do
    }

    const auto fileToLoadCopy = fileToLoad;
    const auto isPresetCopy = isPreset;

    // Restore on a background thread. Plugin instantiation is the slow part
    // and is now done BEFORE the live graph is cleared (see
    // rebuildGraphFromProject), so the baseline input -> output graph keeps
    // passing audio until the very end of the load, when the prepared nodes
    // are swapped in in one quick pass.
    // The thread is a member (sessionLoadThread_) so the destructor can join
    // it, preventing use-after-free if the user quits mid-load.
    if (sessionLoadThread_.joinable())
        sessionLoadThread_.join();

    sessionLoadThread_ = std::thread([this, fileToLoadCopy, isPresetCopy]()
    {
        const bool ok = loadProjectFromFile(fileToLoadCopy);
        if (! ok)
            sessionLoadFailed_.store(true); // unreadable file: never overwrite it

        juce::MessageManager::callAsync([this, ok, isPresetCopy, fileToLoadCopy]()
        {
            sessionRestoreFinished_.store(true);
            if (! ok && isPresetCopy)
            {
                juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                                       host::i18n::tr("error.loadPreset.title"),
                                                       host::i18n::tr("error.loadPreset.message").replace("%1", fileToLoadCopy.getFullPathName()));
            }
            refreshViews(false);
        });
    });

    return true;
}

bool MainWindow::loadProjectFromFile(const juce::File& file)
{
    if (! file.existsAsFile())
        return false;

    host::persist::Project project;
    if (! project.load(file))
        return false;

    rebuildGraphFromProject(project);
    return true;
}

void MainWindow::saveLastSession()
{
    if (! graphEngine)
        return;

    if (lastSessionFile.getFullPathName().isEmpty())
        return;

    // Never overwrite a good session with a half-restored one.
    if (! sessionRestoreFinished_.load() || sessionLoadFailed_.load())
        return;

    auto parent = lastSessionFile.getParentDirectory();
    if (! parent.isDirectory())
        parent.createDirectory();

    if (voicemeeterActive() && ! vmLanes_.empty())
    {
        // Voicemeeter mode: every strip has its own graph and session file.
        for (auto& lane : vmLanes_)
            saveSessionFile(lane->graph, lane->sessionFile, lane->lastSavedJson);
        return;
    }

    saveSessionFile(primaryGraph_ != nullptr ? primaryGraph_ : graphEngine, lastSessionFile, lastSavedSessionJson_);
}

void MainWindow::saveSessionFile(const std::shared_ptr<host::graph::GraphEngine>& graph, const juce::File& file,
                                 juce::String& lastSavedJson)
{
    if (graph == nullptr)
        return;

    host::persist::Project project;
    const auto json = project.serialise(*graph);
    if (json == lastSavedJson)
        return;

    backupSessionFile(file);
    if (file.replaceWithText(json))
        lastSavedJson = json;
}

// Keeps copies of the previous session in session-backups/ (the file as it was
// at startup, then at most one per minute per file; the newest 15 are kept).
void MainWindow::backupSessionFile(const juce::File& file)
{
    if (! file.existsAsFile())
        return;

    const auto key = file.getFullPathName().toStdString();
    const auto now = juce::Time::currentTimeMillis();
    if (const auto it = backupTimes_.find(key); it != backupTimes_.end() && now - it->second < 60000)
        return;

    auto dir = file.getParentDirectory().getChildFile("session-backups");
    dir.createDirectory();
    const auto stem = file.getFileNameWithoutExtension();
    const auto stamp = juce::Time::getCurrentTime().formatted("%Y%m%d_%H%M%S");
    if (! file.copyFileTo(dir.getChildFile(stem + "_" + stamp + ".json")))
        return;
    backupTimes_[key] = now;

    auto backups = dir.findChildFiles(juce::File::findFiles, false, stem + "_*.json");
    std::sort(backups.begin(), backups.end(), [](const juce::File& a, const juce::File& b)
              { return a.getFileName() < b.getFileName(); });
    while (backups.size() > 15)
    {
        backups.getFirst().deleteFile();
        backups.remove(0);
    }
}

void MainWindow::initialiseGraph()
{
    graphEngine->clear();
    const auto engineCfg = deviceEngine.getEngineConfig();
    graphEngine->setEngineFormat(engineCfg.sampleRate, engineCfg.blockSize);

    auto inputId = graphEngine->addNode(std::make_unique<host::graph::nodes::AudioInNode>());
    auto outputId = graphEngine->addNode(std::make_unique<host::graph::nodes::AudioOutNode>());

    graphEngine->setIO(inputId, outputId);
    graphEngine->connect(inputId, outputId);
    graphEngine->prepare();
    refreshViews(false);
}

void MainWindow::rebuildGraphFromProject(const host::persist::Project& project,
                                          std::shared_ptr<host::graph::GraphEngine> targetGraph)
{
    // Rebuild into the given graph (a Voicemeeter lane) or, by default, the one
    // shown in the editor.
    const auto graph = targetGraph != nullptr ? targetGraph : graphEngine;
    if (! graph)
        return;
    const bool targetIsShown = (graph == graphEngine);

    // Serialise rebuilds so a background startup load and a user-triggered
    // Open Project cannot interleave their clear/add/connect/prepare sequences
    // and corrupt the graph. Individual GraphEngine calls are mutex-protected,
    // but the sequence itself must be atomic.
    std::lock_guard<std::mutex> rebuildLock(graphRebuildMutex_);

    const auto engineConfig = deviceEngine.getEngineConfig();

    std::unordered_map<juce::Uuid, host::graph::GraphEngine::NodeId> idMap;
    idMap.reserve(project.getNodes().size());

    std::vector<host::graph::GraphEngine::NodeId> orderedIds;
    orderedIds.reserve(project.getNodes().size());

    juce::StringArray missingPlugins;

    auto createNodeForDefinition = [&](const host::persist::Project::NodeDefinition& definition)
        -> std::unique_ptr<host::graph::Node>
    {
        // Built-in nodes (Gain, EQ, Compressor, Reverb, Delay, routing) go
        // through the factory. Only VST plugins need the bespoke loader below.
        const auto rawType = definition.type.isNotEmpty() ? definition.type : definition.name;

        if (auto node = host::graph::NodeFactory::createFromPersistedName(rawType.toStdString()))
        {
            // Restore saved parameters for effect nodes.
            if (definition.parameters.isNotEmpty())
            {
                // Parameters are stored as JSON in the project; parsed and
                // applied here so presets and projects share the format.
                juce::var paramsVar;
                if (juce::JSON::parse(definition.parameters, paramsVar).wasOk())
                {
                    std::vector<host::graph::NodeParameter> params;
                    if (auto* arr = paramsVar.getArray())
                    {
                        for (const auto& item : *arr)
                        {
                            if (auto* obj = item.getDynamicObject())
                            {
                                host::graph::NodeParameter p;
                                p.id = obj->getProperty("id").toString().toStdString();
                                p.value = obj->getProperty("value");
                                params.push_back(p);
                            }
                        }
                        node->setParameters(params);
                        for (const auto& p : params)
                            if (p.id == "bypass")
                                node->setBypassed(p.value >= 0.5);
                    }
                }
            }
            if (definition.extraState.isNotEmpty())
                node->loadExtraState(definition.extraState.toStdString());
            return node;
        }

        const bool looksLikePlugin = rawType.toLowerCase().removeCharacters(" ") == "vstfx"
                                     || definition.pluginPath.isNotEmpty()
                                     || definition.pluginId.isNotEmpty();

        if (looksLikePlugin)
        {
            host::plugin::PluginInfo info;
            info.id = definition.pluginId.toStdString();
            info.name = definition.name.toStdString();
            info.latency = definition.latency;
            info.ins = definition.inputs > 0 ? definition.inputs : 2;
            info.outs = definition.outputs > 0 ? definition.outputs : 2;

            if (definition.pluginFormat.equalsIgnoreCase("VST2"))
                info.format = host::plugin::PluginFormat::VST2;
            else
                info.format = host::plugin::PluginFormat::VST3;

            if (definition.pluginPath.isNotEmpty())
                info.path = std::filesystem::path(definition.pluginPath.toStdString());

            const auto hydrateFromScanner = [&]()
            {
                if ((! info.path.empty()) && definition.pluginPath.isNotEmpty())
                    return;

                if (! pluginScanner)
                    return;

                const auto discovered = pluginScanner->getDiscoveredPlugins();
                const auto it = std::find_if(discovered.begin(), discovered.end(),
                                             [&](const host::plugin::PluginInfo& candidate)
                                             {
                                                 const bool idMatches = ! info.id.empty() && candidate.id == info.id;
                                                 const bool nameMatches = ! info.name.empty() && candidate.name == info.name;
                                                 return idMatches || nameMatches;
                                             });

                if (it != discovered.end())
                    info = *it;
            };

            hydrateFromScanner();

            const auto pluginFileExists = [&]() -> bool
            {
                if (info.path.empty())
                    return false;

                std::error_code ec;
                const bool exists = std::filesystem::exists(info.path, ec);
                return exists && ec.value() == 0;
            }();

            std::unique_ptr<host::plugin::PluginInstance> instance;

            if (pluginFileExists)
            {
                if (pluginScanner)
                {
                    setLoadingStatus(host::i18n::tr("status.loadingPlugin").replace("%1", juce::String(info.name)));
                    instance = pluginScanner->loader().load(info);
                    setLoadingStatus({});
                }

                if (instance)
                    instance->queryRuntimeInfo(info);

                if (instance && definition.pluginState.getSize() > 0)
                {
                    instance->setState(static_cast<const std::uint8_t*>(definition.pluginState.getData()),
                                       static_cast<std::size_t>(definition.pluginState.getSize()));
                }
            }

            const bool instanceLoaded = (instance != nullptr);
            if (! instanceLoaded)
            {
                const auto descriptor = definition.name.isNotEmpty() ? definition.name : juce::String(info.id);
                missingPlugins.add("• " + descriptor);
            }

            std::optional<host::plugin::PluginInfo> storedInfo;
            if (! info.id.empty() || ! info.name.empty() || ! info.path.empty())
                storedInfo = info;

            auto vstNode = std::make_unique<host::graph::nodes::VstFxNode>(std::move(instance),
                                                                           definition.name.toStdString(),
                                                                           storedInfo);
            if (! instanceLoaded && definition.pluginState.getSize() > 0)
            {
                const auto* bytes = static_cast<const std::uint8_t*>(definition.pluginState.getData());
                vstNode->setPreservedState(std::vector<std::uint8_t>(bytes, bytes + definition.pluginState.getSize()));
            }
            return vstNode;
        }

        return {};
    };

    // Instantiate every node BEFORE touching the live graph. Plugin
    // instantiation is the slow part (can take many seconds); doing it first
    // means the graph is only empty for the brief clear+rebuild window below
    // instead of for the whole load. This keeps audio passing through whatever
    // graph was already running (e.g. the startup baseline) for as long as
    // possible.
    struct PreparedNode
    {
        host::persist::Project::NodeDefinition definition;
        std::unique_ptr<host::graph::Node> node;
    };
    std::vector<PreparedNode> prepared;
    prepared.reserve(project.getNodes().size());

    for (const auto& nodeDef : project.getNodes())
    {
        auto node = createNodeForDefinition(nodeDef);
        if (node == nullptr)
        {
            if (nodeDef.type.isNotEmpty())
                juce::Logger::writeToLog("Unknown node type in project: " + nodeDef.type);
            continue;
        }

        prepared.push_back({ nodeDef, std::move(node) });
    }

    // Now swap into the live graph in one quick pass: clear, add all prepared
    // nodes, connect, set IO, prepare. The graph is empty only for this short
    // window, not for the whole plugin-load phase.
    graph->clear();
    graph->setEngineFormat(engineConfig.sampleRate, engineConfig.blockSize);

    for (auto& prep : prepared)
    {
        const auto& nodeDef = prep.definition;
        auto node = std::move(prep.node);

        host::graph::GraphEngine::NodeId assignedId;

        if (! nodeDef.id.isNull())
        {
            try
            {
                assignedId = graph->addNodeWithId(nodeDef.id, std::move(node));
            }
            catch (const std::exception& e)
            {
                juce::Logger::writeToLog("Failed to reuse node id " + nodeDef.id.toString() + ": " + e.what());
                assignedId = graph->addNode(std::move(node));
            }
        }
        else
        {
            assignedId = graph->addNode(std::move(node));
        }

        if (! nodeDef.id.isNull())
            idMap[nodeDef.id] = assignedId;

        orderedIds.push_back(assignedId);
    }

    if (! project.getConnections().empty())
    {
        for (const auto& connection : project.getConnections())
        {
            const auto fromIt = idMap.find(connection.from);
            const auto toIt = idMap.find(connection.to);
            if (fromIt != idMap.end() && toIt != idMap.end())
            {
                try
                {
                    graph->connect(fromIt->second, toIt->second);
                }
                catch (const std::exception& e)
                {
                    juce::Logger::writeToLog("Failed to connect nodes: " + juce::String(e.what()));
                }
            }
        }
    }
    else
    {
        for (size_t i = 1; i < orderedIds.size(); ++i)
        {
            try
            {
                graph->connect(orderedIds[i - 1], orderedIds[i]);
            }
            catch (const std::exception& e)
            {
                juce::Logger::writeToLog("Failed to connect sequential nodes: " + juce::String(e.what()));
            }
        }
    }

    const auto resolveNodeId = [&](juce::Uuid desiredId, bool useFrontFallback)
    {
        if (! desiredId.isNull())
        {
            const auto it = idMap.find(desiredId);
            if (it != idMap.end())
                return it->second;
        }

        if (! orderedIds.empty())
            return useFrontFallback ? orderedIds.front() : orderedIds.back();

        return host::graph::GraphEngine::NodeId {};
    };

    const auto inputId = resolveNodeId(project.getInputNodeId(), true);
    const auto outputId = resolveNodeId(project.getOutputNodeId(), false);

    if (! inputId.isNull() && ! outputId.isNull())
    {
        try
        {
            graph->setIO(inputId, outputId);
        }
        catch (const std::exception& e)
        {
            juce::Logger::writeToLog("Failed to assign graph IO: " + juce::String(e.what()));
        }
    }

    try
    {
        graph->prepare();
    }
    catch (const std::exception& e)
    {
        juce::Logger::writeToLog("Failed to prepare graph after project rebuild: " + juce::String(e.what()));
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("error.graphPrepare.title"),
                                               host::i18n::tr("error.graphPrepare.message").replace("%1", juce::String(e.what())));
        if (targetIsShown)
            initialiseGraph();
        return;
    }

    // refreshGraph touches JUCE Components and must run on the message
    // thread. This rebuild may have been triggered from a background session
    // load, so defer when we are not on the message thread.
    if (targetIsShown)
    {
        if (juce::MessageManager::getInstance()->isThisTheMessageThread())
        {
            refreshViews(false);
        }
        else
        {
            juce::MessageManager::callAsync([this]() { refreshViews(false); });
        }
    }

    if (missingPlugins.size() > 0)
    {
        const auto missingList = missingPlugins.joinIntoString("\n");
        const auto message = host::i18n::tr("error.missingPlugins.message").replace("%1", missingList);
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("error.missingPlugins.title"),
                                               message);
    }
}

void MainWindow::addPluginToGraph(const host::plugin::PluginInfo& info)
{
    if (! graphEngine)
        return;

    host::plugin::PluginInfo pluginInfo = info;

    std::unique_ptr<host::plugin::PluginInstance> instance;

    try
    {
        setLoadingStatus(host::i18n::tr("status.loadingPlugin").replace("%1", juce::String(pluginInfo.name)));
        instance = pluginScanner->loader().load(pluginInfo);
        setLoadingStatus({});

        if (instance)
            instance->queryRuntimeInfo(pluginInfo);
    }
    catch (const std::exception& e)
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("error.loadPlugin.title"),
                                               host::i18n::tr("error.loadPlugin.failed").replace("%1", juce::String(e.what())));
        return;
    }

    if (! instance)
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("error.loadPlugin.title"),
                                               host::i18n::tr("error.loadPlugin.instantiate"));
        return;
    }

    auto node = std::make_unique<host::graph::nodes::VstFxNode>(std::move(instance), pluginInfo.name, pluginInfo);
    host::graph::GraphEngine::NodeId newNodeId;

    try
    {
        newNodeId = graphEngine->addNode(std::move(node));
    }
    catch (const std::exception& e)
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("error.graphUpdate.title"),
                                               host::i18n::tr("error.graphUpdate.message").replace("%1", juce::String(e.what())));
        return;
    }

    const auto inputId = graphEngine->getInputNode();
    const auto outputId = graphEngine->getOutputNode();

    // Decide where to splice the new node. Preference order:
    //   1. Tail nodes that have no outgoing connection (the user left the
    //      output unconnected) -> chain the new node after them, then connect
    //      the new node to the output. This gives the requested
    //      "input -> new -> output" structure when nothing was wired to the
    //      output yet.
    //   2. Otherwise splice the new node just before the output (the classic
    //      insert-at-end behaviour).
    std::vector<host::graph::GraphEngine::NodeId> sourcesToConnect;
    std::vector<host::graph::GraphEngine::NodeId> nodesBeforeOutput;
    bool spliceBeforeOutput = false;

    auto connections = graphEngine->getConnections();

    // Only nodes reachable from the input node form the signal chain. Stray
    // nodes (not connected to the input) must never be wired into a new node.
    std::unordered_set<std::string> reachable;
    {
        std::vector<host::graph::GraphEngine::NodeId> pending;
        if (! inputId.isNull())
        {
            reachable.insert(inputId.toString().toStdString());
            pending.push_back(inputId);
        }
        while (! pending.empty())
        {
            const auto current = pending.back();
            pending.pop_back();
            for (const auto& connection : connections)
            {
                if (connection.first == current && reachable.insert(connection.second.toString().toStdString()).second)
                    pending.push_back(connection.second);
            }
        }
    }


    if (! outputId.isNull())
    {
        for (const auto& connection : connections)
        {
            if (connection.second == outputId)
                if (reachable.count(connection.first.toString().toStdString()) != 0)
                nodesBeforeOutput.push_back(connection.first);
        }
    }

    // Find tail nodes: registered nodes (excluding input/output/io) that have
    // no outgoing edge at all. These are plugins the user added but never
    // wired onward. Chaining the new node after them is the most useful
    // behaviour because it actually routes their audio somewhere.
    const auto allNodeIds = graphEngine->getNodeIds();
    std::vector<host::graph::GraphEngine::NodeId> tailNodes;
    for (const auto& id : allNodeIds)
    {
        if (id == inputId || id == outputId || id == newNodeId)
            continue;

        bool hasOutgoing = false;
        for (const auto& connection : connections)
        {
            if (connection.first == id)
            {
                hasOutgoing = true;
                break;
            }
        }

        if (! hasOutgoing && reachable.count(id.toString().toStdString()) != 0)
            tailNodes.push_back(id);
    }

    if (nodesBeforeOutput.empty() && ! tailNodes.empty())
    {
        // Chain after the tail nodes; do not touch the output edge yet.
        sourcesToConnect = tailNodes;
    }
    else if (! nodesBeforeOutput.empty())
    {
        // Classic insert-at-end: disconnect the nodes feeding the output and
        // rewire them through the new node.
        spliceBeforeOutput = true;
        sourcesToConnect = nodesBeforeOutput;
        for (const auto& source : sourcesToConnect)
            graphEngine->disconnect(source, outputId);
    }
    else
    {
        // No tail nodes and nothing wired to the output: feed from the input
        // so the chain is input -> new -> output.
        if (! inputId.isNull())
            sourcesToConnect.push_back(inputId);
    }

    for (const auto& source : sourcesToConnect)
    {
        if (source != newNodeId)
            graphEngine->connect(source, newNodeId);
    }

    if (! outputId.isNull())
        graphEngine->connect(newNodeId, outputId);

    bool preparedOK = false;
    try
    {
        graphEngine->prepare();
        preparedOK = true;
    }
    catch (const std::exception& e)
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("error.graphPrepare.title"),
                                               host::i18n::tr("error.graphPrepare.message").replace("%1", juce::String(e.what())));
    }

    if (! preparedOK)
    {
        // Roll back the connections we added so the graph is left in the same
        // shape it was before the failed insert: disconnect everything we
        // wired to/from the new node, then restore the original output edges.
        if (! outputId.isNull())
            graphEngine->disconnect(newNodeId, outputId);

        for (const auto& source : sourcesToConnect)
        {
            if (source != newNodeId)
                graphEngine->disconnect(source, newNodeId);
        }

        if (! outputId.isNull())
        {
            // Restore the original output edges. Only the splice-before-output
            // path actually disconnected them; in the tail path there was
            // nothing wired to the output, so restoring amounts to reconnecting
            // input -> output when no tail/sources existed.
            if (spliceBeforeOutput)
            {
                for (const auto& source : nodesBeforeOutput)
                    graphEngine->connect(source, outputId);
            }
            else if (nodesBeforeOutput.empty() && ! inputId.isNull())
            {
                graphEngine->connect(inputId, outputId);
            }
        }

        try
        {
            graphEngine->prepare();
        }
        catch (const std::exception&)
        {
            // If preparation still fails, let the user fix connections manually.
        }
    }

   refreshViews(true);
   if (! newNodeId.isNull())
       graphView.focusOnNode(newNodeId);
}

void MainWindow::addBuiltinNodeToGraph(const std::string& typeId)
{
    auto node = host::graph::NodeFactory::create(typeId);
    if (! node)
        return;

    // Audio In / Audio Out are structural and must not be inserted mid-chain.
    if (typeId == "AudioIn" || typeId == "AudioOut")
    {
        try
        {
            const auto id = graphEngine->addNode(std::move(node));
            graphEngine->prepare();
            refreshViews(true);
            graphView.focusOnNode(id);
        }
        catch (const std::exception&)
        {
        }
        return;
    }

    host::graph::GraphEngine::NodeId newNodeId;
    try
    {
        newNodeId = graphEngine->addNode(std::move(node));
    }
    catch (const std::exception&)
    {
        return;
    }

    // Insert between the current chain tail and the output, mirroring how
    // plugins are added so the effect sits in the signal path immediately.
    const auto inputId = graphEngine->getInputNode();
    const auto outputId = graphEngine->getOutputNode();

    auto connections = graphEngine->getConnections();

    // Only nodes reachable from the input node form the signal chain. Stray
    // nodes (not connected to the input) must never be wired into a new node.
    std::unordered_set<std::string> reachable;
    {
        std::vector<host::graph::GraphEngine::NodeId> pending;
        if (! inputId.isNull())
        {
            reachable.insert(inputId.toString().toStdString());
            pending.push_back(inputId);
        }
        while (! pending.empty())
        {
            const auto current = pending.back();
            pending.pop_back();
            for (const auto& connection : connections)
            {
                if (connection.first == current && reachable.insert(connection.second.toString().toStdString()).second)
                    pending.push_back(connection.second);
            }
        }
    }

    std::vector<host::graph::GraphEngine::NodeId> nodesBeforeOutput;
    for (const auto& connection : connections)
    {
        if (connection.second == outputId && ! outputId.isNull())
            if (reachable.count(connection.first.toString().toStdString()) != 0)
                nodesBeforeOutput.push_back(connection.first);
    }

    // Prefer chaining after tail nodes (no outgoing edge) so a half-wired
    // graph still routes audio through the new effect. Falls back to the
    // classic insert-before-output splice, and finally to input -> new ->
    // output when nothing is wired yet. Mirrors addPluginToGraph().
    std::vector<host::graph::GraphEngine::NodeId> sourcesToConnect;
    bool spliceBeforeOutput = false;

    const auto allNodeIds = graphEngine->getNodeIds();
    std::vector<host::graph::GraphEngine::NodeId> tailNodes;
    for (const auto& id : allNodeIds)
    {
        if (id == inputId || id == outputId || id == newNodeId)
            continue;

        bool hasOutgoing = false;
        for (const auto& connection : connections)
        {
            if (connection.first == id)
            {
                hasOutgoing = true;
                break;
            }
        }

        if (! hasOutgoing && reachable.count(id.toString().toStdString()) != 0)
            tailNodes.push_back(id);
    }

    if (nodesBeforeOutput.empty() && ! tailNodes.empty())
    {
        sourcesToConnect = tailNodes;
    }
    else if (! nodesBeforeOutput.empty())
    {
        spliceBeforeOutput = true;
        sourcesToConnect = nodesBeforeOutput;
        for (const auto& source : sourcesToConnect)
            graphEngine->disconnect(source, outputId);
    }
    else if (! inputId.isNull())
    {
        sourcesToConnect.push_back(inputId);
    }

    for (const auto& source : sourcesToConnect)
        if (source != newNodeId)
            graphEngine->connect(source, newNodeId);

    if (! outputId.isNull())
        graphEngine->connect(newNodeId, outputId);

    try
    {
        graphEngine->prepare();
    }
    catch (const std::exception&)
    {
    }

    refreshViews(true);
    if (! newNodeId.isNull())
        graphView.focusOnNode(newNodeId);
}

void MainWindow::loadProject()
{
    juce::FileChooser chooser(host::i18n::tr("fileChooser.openProject"),
                              juce::File::getSpecialLocation(juce::File::userDocumentsDirectory),
                              "*.json");
    if (! chooser.browseForFileToOpen())
        return;

    auto file = chooser.getResult();
    if (! loadProjectFromFile(file))
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               host::i18n::tr("error.loadProject.title"),
                                               host::i18n::tr("error.loadProject.message"));
    }
}

void MainWindow::saveProject()
{
    juce::FileChooser chooser(host::i18n::tr("fileChooser.saveProject"),
                              juce::File::getSpecialLocation(juce::File::userDocumentsDirectory),
                              "*.json");
    if (! chooser.browseForFileToSave(true))
        return;

    host::persist::Project project;
    project.save(chooser.getResult(), *graphEngine);
}
