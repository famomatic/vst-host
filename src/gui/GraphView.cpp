#include "gui/GraphView.h"

#include "util/Localization.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gui/LevelMeter.h"
#include "graph/Nodes/VstFx.h"
#include "graph/NodeFactory.h"

namespace host::gui
{
using host::i18n::tr;
namespace
{
    constexpr float kNodeWidth = 180.0f;
    constexpr float kNodeHeight = 96.0f;
    constexpr float kNodeCornerRadius = 8.0f;
    constexpr float kConnectorRadius = 7.0f;
    constexpr float kConnectorHitRadius = kConnectorRadius + 4.0f;
    constexpr float kNodeHorizontalSpacing = 200.0f;
    constexpr float kDefaultTop = 80.0f;

    // Layered left-to-right layout used when several nodes need a position at
    // once (project / preset load). Each node goes in a column equal to its
    // longest distance from a source node; inside a column nodes are ordered by
    // the average vertical position of their predecessors (fewer crossing
    // wires), and every column is centred on a common horizontal axis.
    std::unordered_map<std::string, juce::Point<float>>
    computeLayeredLayout(const std::vector<juce::Uuid>& nodeIds,
                         const std::vector<std::pair<juce::Uuid, juce::Uuid>>& connections,
                         const juce::Uuid& inputId,
                         const juce::Uuid& outputId)
    {
        const size_t n = nodeIds.size();
        std::unordered_map<std::string, size_t> indexOf;
        for (size_t i = 0; i < n; ++i)
            indexOf[nodeIds[i].toString().toStdString()] = i;

        std::vector<std::vector<size_t>> preds(n), succs(n);
        std::vector<int> indegree(n, 0);
        for (const auto& c : connections)
        {
            const auto f = indexOf.find(c.first.toString().toStdString());
            const auto t = indexOf.find(c.second.toString().toStdString());
            if (f == indexOf.end() || t == indexOf.end() || f->second == t->second)
                continue;
            succs[f->second].push_back(t->second);
            preds[t->second].push_back(f->second);
            ++indegree[t->second];
        }

        // Longest-path depth via Kahn's algorithm.
        std::vector<int> depth(n, 0);
        std::vector<size_t> ready;
        for (size_t i = 0; i < n; ++i)
            if (indegree[i] == 0)
                ready.push_back(i);
        for (size_t head = 0; head < ready.size(); ++head)
        {
            const auto u = ready[head];
            for (const auto v : succs[u])
            {
                depth[v] = std::max(depth[v], depth[u] + 1);
                if (--indegree[v] == 0)
                    ready.push_back(v);
            }
        }

        // Nothing is wired yet: lay the nodes out in creation order as a row
        // (input first, output last) instead of stacking them all in one column.
        if (succs.empty() || std::all_of(succs.begin(), succs.end(), [](const auto& v) { return v.empty(); }))
        {
            int column = 0;
            for (size_t i = 0; i < n; ++i)
            {
                const bool isOut = ! outputId.isNull() && nodeIds[i] == outputId;
                const bool isIn = ! inputId.isNull() && nodeIds[i] == inputId;
                depth[i] = isIn ? 0 : (isOut ? -1 : ++column);
            }
            for (size_t i = 0; i < n; ++i)
                if (depth[i] < 0)
                    depth[i] = column + 1;
        }

        int maxDepth = 0;
        for (size_t i = 0; i < n; ++i)
            maxDepth = std::max(maxDepth, depth[i]);
        // The output node always sits in the last column, the input in the first.
        if (! outputId.isNull())
            if (const auto it = indexOf.find(outputId.toString().toStdString()); it != indexOf.end())
                depth[it->second] = maxDepth;
        if (! inputId.isNull())
            if (const auto it = indexOf.find(inputId.toString().toStdString()); it != indexOf.end())
                depth[it->second] = 0;

        std::vector<std::vector<size_t>> columns(static_cast<size_t>(maxDepth) + 1);
        for (size_t i = 0; i < n; ++i)
            columns[static_cast<size_t>(depth[i])].push_back(i);

        const float colStep = kNodeWidth + 70.0f;
        const float rowStep = kNodeHeight + 40.0f;
        size_t maxRows = 1;
        for (const auto& col : columns)
            maxRows = std::max(maxRows, col.size());
        const float axisY = kDefaultTop + (static_cast<float>(maxRows) * rowStep) * 0.5f;

        std::vector<float> rowY(n, axisY);
        std::unordered_map<std::string, juce::Point<float>> result;
        for (size_t c = 0; c < columns.size(); ++c)
        {
            auto& col = columns[c];
            const auto barycentre = [&](size_t i)
            {
                if (preds[i].empty())
                    return -1.0f; // sources keep their original order, ahead of ordered nodes
                float sum = 0.0f;
                for (const auto p : preds[i])
                    sum += rowY[p];
                return sum / static_cast<float>(preds[i].size());
            };
            std::stable_sort(col.begin(), col.end(), [&](size_t a, size_t b) { return barycentre(a) < barycentre(b); });

            const float height = static_cast<float>(col.size()) * rowStep;
            for (size_t r = 0; r < col.size(); ++r)
            {
                const float y = axisY - height * 0.5f + static_cast<float>(r) * rowStep;
                rowY[col[r]] = y;
                result[nodeIds[col[r]].toString().toStdString()] = { 40.0f + static_cast<float>(c) * colStep, y };
            }
        }
        return result;
    }
}

class GraphView::NodeComponent : public juce::Component
{
public:
    enum class Role
    {
        General,
        Input,
        Output,
        Plugin
    };

    NodeComponent(GraphView& ownerIn,
                  NodeId idIn,
                  juce::String nameIn,
                  Role roleIn,
                  int inputsIn,
                  int outputsIn)
        : owner(ownerIn),
          nodeId(idIn),
          displayName(std::move(nameIn)),
          nodeRole(roleIn),
          numInputs(std::max(0, inputsIn)),
          numOutputs(std::max(0, outputsIn))
    {
        setSize(static_cast<int>(kNodeWidth), static_cast<int>(kNodeHeight));
        setInterceptsMouseClicks(true, true);
    }

    [[nodiscard]] NodeId getId() const noexcept { return nodeId; }
    [[nodiscard]] Role getRole() const noexcept { return nodeRole; }

    void updateMeter(float peakL, float peakR)
    {
        if (meter.update(peakL, peakR))
            repaint(meterArea());
    }

    void setDisplayName(const juce::String& newName)
    {
        if (displayName != newName)
        {
            displayName = newName;
            repaint();
        }
    }

    // Plug-in format tag ("VST2"/"VST3") drawn in the node's top-right corner.
    void setFormatBadge(const juce::String& newBadge)
    {
        if (formatBadge != newBadge)
        {
            formatBadge = newBadge;
            repaint();
        }
    }

    void setIO(int inputs, int outputs)
    {
        inputs = std::max(0, inputs);
        outputs = std::max(0, outputs);
        if (numInputs != inputs || numOutputs != outputs)
        {
            numInputs = inputs;
            numOutputs = outputs;
            repaint();
        }
    }

    void setRole(Role newRole)
    {
        if (nodeRole != newRole)
        {
            nodeRole = newRole;
            repaint();
        }
    }

    void setSelected(bool shouldBeSelected)
    {
        if (isSelected != shouldBeSelected)
        {
            isSelected = shouldBeSelected;
            repaint();
        }
    }

    [[nodiscard]] juce::Point<float> getInputConnectorPosition() const
    {
        return {
            static_cast<float>(getX()) + 12.0f,
            static_cast<float>(getY()) + static_cast<float>(getHeight()) / 2.0f
        };
    }

    [[nodiscard]] juce::Point<float> getOutputConnectorPosition() const
    {
        return {
            static_cast<float>(getX()) + static_cast<float>(getWidth()) - 12.0f,
            static_cast<float>(getY()) + static_cast<float>(getHeight()) / 2.0f
        };
    }

    [[nodiscard]] bool isPointOverInput(juce::Point<float> parentSpacePoint) const
    {
        const auto localPoint = parentSpacePoint - juce::Point<float>(static_cast<float>(getX()),
                                                                      static_cast<float>(getY()));
        return localPoint.getDistanceFrom({ 12.0f, getHeight() / 2.0f }) <= kConnectorHitRadius;
    }

    [[nodiscard]] bool isPointOverOutput(juce::Point<float> parentSpacePoint) const
    {
        const auto localPoint = parentSpacePoint - juce::Point<float>(static_cast<float>(getX()),
                                                                      static_cast<float>(getY()));
        return localPoint.getDistanceFrom({ getWidth() - 12.0f, getHeight() / 2.0f }) <= kConnectorHitRadius;
    }

    void paint(juce::Graphics& g) override
    {
        auto bounds = getLocalBounds().toFloat();

        g.setColour(juce::Colours::black.withAlpha(0.6f));
        g.fillRoundedRectangle(bounds, kNodeCornerRadius);

        if (isSelected)
        {
            g.setColour(juce::Colours::goldenrod.withAlpha(0.35f));
            g.fillRoundedRectangle(bounds.reduced(2.0f), kNodeCornerRadius);
        }

        g.setColour(pickRoleColour(nodeRole));
        g.drawRoundedRectangle(bounds, kNodeCornerRadius, 2.0f);

        if (isSelected)
        {
            g.setColour(juce::Colours::goldenrod);
            g.drawRoundedRectangle(bounds.reduced(2.0f), kNodeCornerRadius, 2.0f);
        }

        g.setColour(juce::Colours::white);
        const auto titleOptions = juce::FontOptions().withHeight(16.0f).withStyle("Bold");
        g.setFont(juce::Font(titleOptions));
        auto titleArea = bounds.reduced(12).toNearestInt();
        if (formatBadge.isNotEmpty())
        {
            const auto badgeArea = juce::Rectangle<float>(bounds.getRight() - 52.0f, bounds.getY() + 8.0f, 44.0f, 18.0f);
            g.setColour((formatBadge == "VST3" ? juce::Colours::steelblue : juce::Colours::darkorange).withAlpha(0.85f));
            g.fillRoundedRectangle(badgeArea, 4.0f);
            g.setColour(juce::Colours::white);
            g.setFont(juce::Font(juce::FontOptions().withHeight(11.0f).withStyle("Bold")));
            g.drawText(formatBadge, badgeArea.toNearestInt(), juce::Justification::centred);
            titleArea.removeFromRight(46);
            g.setColour(juce::Colours::white);
        }
        g.drawFittedText(displayName, titleArea, juce::Justification::topLeft, 2);

        juce::String ioText = tr("graph.io");
        ioText = ioText.replace("%1", juce::String(numInputs))
                       .replace("%2", juce::String(numOutputs));
        g.setColour(juce::Colours::lightgrey);
        g.setFont(12.0f);
        g.drawText(ioText,
                   juce::Rectangle<int>(0, 0, getWidth(), getHeight()).reduced(14, 0).withTrimmedTop(36).withHeight(18),
                   juce::Justification::topLeft);

        meter.paint(g, meterArea());

        drawConnector(g, { 12.0f, getHeight() / 2.0f }, numInputs > 0 || nodeRole == Role::Output);
        drawConnector(g, { getWidth() - 12.0f, getHeight() / 2.0f }, numOutputs > 0 || nodeRole == Role::Input);
    }

    void mouseDown(const juce::MouseEvent& event) override
    {
        owner.selectNode(nodeId);
        owner.grabKeyboardFocus();

        if (event.mods.isPopupMenu())
        {
            owner.showNodeContextMenu(nodeId, event.getScreenPosition());
            return;
        }

        auto* parent = getParentComponent();
        if (parent == nullptr)
            return;

        const auto parentPos = event.getEventRelativeTo(parent).position;

        // Node components are scaled by setTransform(zoom), so mouse positions
        // relative to the parent are in zoomed screen space while the connector
        // hit tests work in un-zoomed parent space.
        if (isPointOverOutput(parentPos / owner.getZoom()))
        {
            draggingConnection = true;
            owner.beginConnectionDrag(nodeId, getOutputConnectorPosition());
            owner.updateConnectionDrag(parentPos);
            return;
        }

        draggingNode = true;
        // Capture the starting world position and the mouse origin so the drag
        // can be scaled by the graph zoom. ComponentDragger works in pixels,
        // which would move nodes too fast when zoomed in.
        dragStartWorld_ = owner.getNodePosition(nodeId);
        // getOffsetFromDragStart() is screen-relative, so it stays stable as
        // the component moves. Using event.position (component-local) would
        // create a feedback loop: moving the node shifts the local origin, so
        // the same screen position reports a different local position each
        // frame, producing the stutter / under-movement the user saw.
        dragger.startDraggingComponent(this, event);
    }

    void mouseDrag(const juce::MouseEvent& event) override
    {
        auto* parent = getParentComponent();
        if (parent == nullptr)
            return;

        if (draggingConnection)
        {
            owner.updateConnectionDrag(event.getEventRelativeTo(parent).position);
            return;
        }

        if (draggingNode)
        {
            // Screen-space drag distance converted to world units (pixels / zoom).
            // getOffsetFromDragStart() is NOT usable here: the node component is
            // scaled by setTransform(zoom), so it reports in the component's own
            // un-zoomed units and dividing it by zoom again under-moves the node.
            const float z = owner.getZoom();
            const auto delta = (event.getScreenPosition() - event.getMouseDownScreenPosition()).toFloat() / z;
            const juce::Point<float> newWorld { dragStartWorld_.x + delta.x,
                                                dragStartWorld_.y + delta.y };
            owner.setNodePosition(nodeId, newWorld);
            owner.updateNodePositionFromWorld(nodeId, newWorld);
        }
    }

    void mouseUp(const juce::MouseEvent& event) override
    {
        auto* parent = getParentComponent();
        if (parent == nullptr)
            return;

        if (draggingConnection)
        {
            draggingConnection = false;
            owner.completeConnectionDragAt(event.getEventRelativeTo(parent).position);
            return;
        }

        if (draggingNode)
        {
            draggingNode = false;
            owner.updateNodePositionFromWorld(nodeId, owner.getNodePosition(nodeId));
        }
    }

    void mouseDoubleClick(const juce::MouseEvent& event) override
    {
        if (event.mods.isLeftButtonDown())
            static_cast<void>(owner.openNodeSettings(nodeId));
    }

private:
    void drawConnector(juce::Graphics& g, juce::Point<float> centre, bool enabled) const
    {
        const juce::Colour fill = enabled ? pickRoleColour(nodeRole) : juce::Colours::darkgrey;
        g.setColour(fill.withMultipliedAlpha(enabled ? 1.0f : 0.6f));
        g.fillEllipse(juce::Rectangle<float>(kConnectorRadius * 2.0f, kConnectorRadius * 2.0f).withCentre(centre));
        g.setColour(juce::Colours::black.withAlpha(0.8f));
        g.drawEllipse(juce::Rectangle<float>(kConnectorRadius * 2.0f, kConnectorRadius * 2.0f).withCentre(centre), 1.2f);
    }

    static juce::Colour pickRoleColour(Role role) noexcept
    {
        switch (role)
        {
            case Role::Input:  return juce::Colours::skyblue;
            case Role::Output: return juce::Colours::mediumseagreen;
            case Role::Plugin: return juce::Colours::orange;
            default:           return juce::Colours::darkorange;
        }
    }

    GraphView& owner;
    NodeId nodeId;
    juce::String displayName;
    juce::String formatBadge;
    Role nodeRole { Role::General };
    bool isSelected { false };
    StereoMeter meter;
    [[nodiscard]] juce::Rectangle<int> meterArea() const { return { 24, getHeight() - 26, getWidth() - 48, 16 }; }
    int numInputs;
    int numOutputs;
    juce::ComponentDragger dragger;
    bool draggingConnection { false };
    bool draggingNode { false };
    juce::Point<float> dragStartWorld_ {};
};

GraphView::GraphView()
{
    setInterceptsMouseClicks(true, true);
    setWantsKeyboardFocus(true);
    startTimerHz(30);
}

GraphView::~GraphView()
{
    stopTimer();
}

void GraphView::timerCallback()
{
    if (! graph || ! isShowing())
        return;

    for (const auto& component : nodeComponents)
    {
        float l = 0.0f, r = 0.0f;
        graph->takeNodePeaks(component->getId(), l, r);
        component->updateMeter(l, r);
    }
}

void GraphView::setOnRequestNodeSettings(std::function<void(NodeId)> callback)
{
    onRequestNodeSettings = std::move(callback);
}

void GraphView::setOnRequestAddNode(std::function<void(const std::string&)> callback)
{
    onRequestAddNode = std::move(callback);
}

void GraphView::setGraph(std::shared_ptr<host::graph::GraphEngine> graphEngine)
{
    graph = std::move(graphEngine);
    selectedNode = {};
    viewOffset = {};
    nodePositions.clear();
    nodeLookup.clear();
    nodeComponents.clear();
    removeAllChildren();
    refreshGraph(false);
}

void GraphView::refreshGraph(bool preservePositions)
{
    syncNodes(preservePositions);
}

void GraphView::paint(juce::Graphics& g)
{
    g.fillAll(juce::Colours::darkgrey.darker(0.4f));

    const auto bounds = getLocalBounds().toFloat();
    const float gridSize = 64.0f * zoom_;
    const float startX = std::fmod(-viewOffset.x * zoom_, gridSize);
    const float startY = std::fmod(-viewOffset.y * zoom_, gridSize);
    g.setColour(juce::Colours::black.withAlpha(0.25f));
    for (float x = startX; x < bounds.getWidth(); x += gridSize)
        g.drawVerticalLine(static_cast<int>(std::round(x)), 0.0f, bounds.getHeight());
    for (float y = startY; y < bounds.getHeight(); y += gridSize)
        g.drawHorizontalLine(static_cast<int>(std::round(y)), 0.0f, bounds.getWidth());

    drawConnections(g);

    if (nodeComponents.empty())
    {
        g.setColour(juce::Colours::white.withAlpha(0.8f));
        g.setFont(16.0f);
        g.drawText(tr("graph.empty"),
                   getLocalBounds(),
                   juce::Justification::centred);
    }

    drawScrollIndicators(g);
}

void GraphView::resized()
{
    setViewOffset(viewOffset);
}

void GraphView::syncNodes(bool preservePositions)
{
    if (! graph)
    {
        nodeLookup.clear();
        nodePositions.clear();
        nodeComponents.clear();
        removeAllChildren();
        repaint();
        return;
    }

    auto nodeIds = graph->getNodeIds();
    std::unordered_set<std::string> seen;
    seen.reserve(nodeIds.size());

    const auto inputId = graph->getInputNode();
    const auto outputId = graph->getOutputNode();
    int newPlacementIndex = 0;

    // When several nodes need a position at once (loading a project/preset),
    // lay them out by connection structure instead of in creation order.
    int unplacedCount = 0;
    for (const auto& id : nodeIds)
    {
        const auto key = id.toString().toStdString();
        if (findNodeComponent(id) == nullptr && (! preservePositions || nodePositions.find(key) == nodePositions.end()))
            ++unplacedCount;
    }
    std::unordered_map<std::string, juce::Point<float>> layered;
    if (unplacedCount > 1)
        layered = computeLayeredLayout(nodeIds, graph->getConnections(), inputId, outputId);

    for (const auto& id : nodeIds)
    {
        const auto key = id.toString().toStdString();
        seen.insert(key);

        auto node = graph->getNode(id);
        juce::String displayName = node != nullptr ? juce::String(node->name()) : tr("graph.node.default");

        NodeComponent::Role role = NodeComponent::Role::General;
        if (! inputId.isNull() && id == inputId)
            role = NodeComponent::Role::Input;
        else if (! outputId.isNull() && id == outputId)
            role = NodeComponent::Role::Output;

        int inputs = 2;
        int outputs = 2;
        juce::String formatBadge;

        if (role == NodeComponent::Role::Input)
        {
            inputs = 0;
            outputs = 2;
        }
        else if (role == NodeComponent::Role::Output)
        {
            inputs = 2;
            outputs = 0;
        }

        if (auto* vstNode = dynamic_cast<host::graph::nodes::VstFxNode*>(node.get()))
        {
            if (auto info = vstNode->pluginInfo())
            {
                inputs = info->ins > 0 ? info->ins : 2;
                outputs = info->outs > 0 ? info->outs : 2;
                formatBadge = info->format == host::plugin::PluginFormat::VST2 ? "VST2" : "VST3";
            }
            role = NodeComponent::Role::Plugin;
        }

        NodeComponent* component = findNodeComponent(id);
        if (component == nullptr)
        {
            auto newComponent = std::make_unique<NodeComponent>(*this, id, displayName, role, inputs, outputs);
            component = newComponent.get();
            component->setFormatBadge(formatBadge);
            addAndMakeVisible(component);
            nodeLookup[key] = component;
            nodeComponents.push_back(std::move(newComponent));

            if (const auto layoutIt = layered.find(key);
                layoutIt != layered.end() && (! preservePositions || nodePositions.find(key) == nodePositions.end()))
            {
                nodePositions[key] = layoutIt->second;
            }
            else if (! preservePositions || nodePositions.find(key) == nodePositions.end())
            {
                const float column = static_cast<float>(newPlacementIndex % 5);
                const float row = static_cast<float>(newPlacementIndex / 5);
                // Place new nodes near the centre of the current view, in world
                // units. The screen centre is converted to world coordinates by
                // dividing by the zoom factor so the node appears under the
                // cursor area regardless of zoom level.
                const float centreWorldX = viewOffset.x + (static_cast<float>(getWidth()) / 2.0f) / zoom_;
                const float centreWorldY = viewOffset.y + (static_cast<float>(getHeight()) / 2.0f) / zoom_;
                const float baseX = std::max(0.0f, centreWorldX - kNodeWidth / 2.0f);
                const float baseY = std::max(kDefaultTop, centreWorldY - kNodeHeight / 2.0f);
                const float x = baseX + (column * kNodeHorizontalSpacing);
                const float y = baseY + (row * (kNodeHeight + 40.0f));
                nodePositions[key] = { x, y };
                ++newPlacementIndex;
            }
        }
        else
        {
            component->setDisplayName(displayName);
            component->setFormatBadge(formatBadge);
            component->setRole(role);
            component->setIO(inputs, outputs);
        }

        if (const auto posIt = nodePositions.find(key); posIt != nodePositions.end())
        {
            const auto& pos = posIt->second;
            component->setTopLeftPosition(static_cast<int>(std::round(pos.x)),
                                          static_cast<int>(std::round(pos.y)));
        }
    }

    for (auto it = nodeComponents.begin(); it != nodeComponents.end();)
    {
        const auto key = it->get()->getId().toString().toStdString();
        if (seen.find(key) == seen.end())
        {
            removeChildComponent(it->get());
            nodeLookup.erase(key);
            nodePositions.erase(key);
            it = nodeComponents.erase(it);
        }
        else
        {
            ++it;
        }
    }

    if (! selectedNode.isNull())
    {
        const auto selectedKey = selectedNode.toString().toStdString();
        if (nodeLookup.find(selectedKey) == nodeLookup.end())
            selectedNode = {};
    }

    updateSelectionVisuals();
    updateComponentPositions();
    repaint();
}

void GraphView::updateComponentPositions()
{
    const auto tf = juce::AffineTransform::scale(zoom_);
    for (const auto& component : nodeComponents)
    {
        if (component == nullptr)
            continue;

        const auto key = component->getId().toString().toStdString();
        if (const auto posIt = nodePositions.find(key); posIt != nodePositions.end())
        {
            const auto& world = posIt->second;
            // Place at the un-zoomed view position and apply a scale transform
            // so the node (its paint, hit-test and child layout) scales as a
            // unit. getX()/getY() then return the transform-agnostic position,
            // which is what the connector helpers use, so we multiply by zoom_
            // when reading them back in screen space.
            const auto viewPos = world - viewOffset;
            component->setTopLeftPosition(static_cast<int>(std::round(viewPos.x)),
                                          static_cast<int>(std::round(viewPos.y)));
            component->setTransform(tf);
        }
    }
}

void GraphView::updateNodePosition(NodeId id, juce::Point<float> topLeft)
{
    if (id.isNull())
        return;

    const juce::Point<float> world { topLeft.x + viewOffset.x, topLeft.y + viewOffset.y };
    const auto key = id.toString().toStdString();
    nodePositions[key] = world;

    if (auto* component = findNodeComponent(id))
    {
        const auto viewPos = world - viewOffset;
        component->setTopLeftPosition(static_cast<int>(std::round(viewPos.x)),
                                      static_cast<int>(std::round(viewPos.y)));
    }

    repaint();
}

juce::Point<float> GraphView::getNodePosition(NodeId id) const
{
    const auto key = id.toString().toStdString();
    const auto it = nodePositions.find(key);
    if (it != nodePositions.end())
        return it->second;
    return {};
}

void GraphView::setNodePosition(NodeId id, juce::Point<float> world)
{
    if (id.isNull())
        return;
    const auto key = id.toString().toStdString();
    nodePositions[key] = world;
}

void GraphView::updateNodePositionFromWorld(NodeId id, juce::Point<float> world)
{
    if (id.isNull())
        return;

    if (auto* component = findNodeComponent(id))
    {
        // Components are placed at the un-zoomed view position and scaled via
        // setTransform, so the component position is world - viewOffset (no
        // zoom factor here).
        const auto viewPos = world - viewOffset;
        component->setTopLeftPosition(static_cast<int>(std::round(viewPos.x)),
                                      static_cast<int>(std::round(viewPos.y)));
    }
    repaint();
}

void GraphView::focusOnNode(NodeId id)
{
    if (id.isNull())
        return;

    selectNode(id);
    centerOnSelectedNode();
    grabKeyboardFocus();
}

void GraphView::deselectAll()
{
    if (selectedNode.isNull())
        return;

    selectedNode = {};
    updateSelectionVisuals();
    repaint();
}

void GraphView::mouseDown(const juce::MouseEvent& event)
{
    grabKeyboardFocus();

    if (event.mods.isPopupMenu())
    {
        showBackgroundMenu(event.getScreenPosition());
        return;
    }

    if (event.mods.isLeftButtonDown() && ! event.mods.isAnyModifierKeyDown())
        deselectAll();

    isPanning = event.mods.isMiddleButtonDown()
                || event.mods.isAltDown()
                || (event.mods.isLeftButtonDown() && ! event.mods.isAnyModifierKeyDown());

    panAnchor = event.position;
    panStartOffset = viewOffset;
}

void GraphView::mouseDrag(const juce::MouseEvent& event)
{
    if (! isPanning)
        return;

    const auto delta = event.position - panAnchor;
    setViewOffset(panStartOffset - juce::Point<float>(delta.x, delta.y));
}

void GraphView::mouseUp(const juce::MouseEvent&)
{
    isPanning = false;
}

bool GraphView::keyPressed(const juce::KeyPress& key)
{
    const auto code = key.getKeyCode();
    const auto mods = key.getModifiers();

    if (code == juce::KeyPress::returnKey && ! mods.isAnyModifierKeyDown())
    {
        if (! selectedNode.isNull() && openNodeSettings(selectedNode))
            return true;
    }

    if (code == juce::KeyPress::deleteKey || code == juce::KeyPress::backspaceKey)
    {
        deleteSelectedNode();
        return true;
    }

    if (code == juce::KeyPress::escapeKey)
    {
        deselectAll();
        return true;
    }

    if (mods.isCommandDown())
    {
        constexpr float nudgeAmount = 12.0f;
        if (code == juce::KeyPress::leftKey)
        {
            nudgeSelectedNode({ -nudgeAmount, 0.0f });
            return true;
        }
        if (code == juce::KeyPress::rightKey)
        {
            nudgeSelectedNode({ nudgeAmount, 0.0f });
            return true;
        }
        if (code == juce::KeyPress::upKey)
        {
            nudgeSelectedNode({ 0.0f, -nudgeAmount });
            return true;
        }
        if (code == juce::KeyPress::downKey)
        {
            nudgeSelectedNode({ 0.0f, nudgeAmount });
            return true;
        }

        if (code == 'F' || code == 'f')
        {
            centerOnSelectedNode();
            return true;
        }
    }

    return false;
}

void GraphView::showBackgroundMenu(juce::Point<int> screenPosition)
{
    juce::PopupMenu menu;
    enum MenuAction
    {
       focusItemId = 1,
       resetItemId = 2,
       clearItemId = 3,
       addNodeBase = 1000
   };

   if (! selectedNode.isNull())
       menu.addItem(focusItemId, tr("graph.menu.focus"));

    // Add-node submenu, grouped by category via NodeFactory descriptors so
    // new effect nodes appear here automatically once registered.
    if (onRequestAddNode)
    {
        const auto& descriptors = host::graph::NodeFactory::getDescriptors();
        std::unordered_map<std::string, juce::PopupMenu> byCategory;
        std::vector<std::string> categoryOrder;
        int id = addNodeBase;
        for (const auto& d : descriptors)
        {
            if (byCategory.find(d.category) == byCategory.end())
                categoryOrder.push_back(d.category);
            byCategory[d.category].addItem(id++, d.displayName);
        }

        juce::PopupMenu addMenu;
        for (const auto& category : categoryOrder)
            addMenu.addSubMenu(juce::String(category), std::move(byCategory[category]));

        menu.addSubMenu(tr("graph.menu.addNode"), std::move(addMenu));
    }

   menu.addItem(resetItemId, tr("graph.menu.resetView"));
   menu.addItem(clearItemId, tr("graph.menu.clearSelection"));

    menu.showMenuAsync(juce::PopupMenu::Options().withTargetScreenArea({ screenPosition.x, screenPosition.y, 1, 1 }),
                       [this](int result)
                       {
                           switch (result)
                           {
                               case focusItemId: centerOnSelectedNode(); break;
                               case resetItemId: setViewOffset({}); break;
                              case clearItemId: deselectAll(); break;
                              default:
                                  if (result >= addNodeBase && onRequestAddNode)
                                  {
                                      const auto& descriptors = host::graph::NodeFactory::getDescriptors();
                                      const auto index = static_cast<size_t>(result - addNodeBase);
                                      if (index < descriptors.size())
                                          onRequestAddNode(descriptors[index].typeId);
                                  }
                                  break;
                          }
                      });
}

void GraphView::beginConnectionDrag(NodeId id, juce::Point<float> startPosition)
{
    if (id.isNull())
        return;

    isDraggingConnection = true;
    connectionSource = id;
    connectionDragPoint = startPosition;
    repaint();
}

void GraphView::updateConnectionDrag(juce::Point<float> currentPosition)
{
    if (! isDraggingConnection)
        return;

    connectionDragPoint = currentPosition;
    repaint();
}

void GraphView::completeConnectionDragAt(juce::Point<float> position)
{
    if (! isDraggingConnection || connectionSource.isNull() || ! graph)
    {
        cancelConnectionDrag();
        return;
    }

    NodeComponent* targetComponent = nullptr;
    for (const auto& entry : nodeComponents)
    {
        auto* candidate = entry.get();
        if (candidate == nullptr || candidate->getId() == connectionSource)
            continue;

        if (candidate->isPointOverInput(position / zoom_))
        {
            targetComponent = candidate;
            break;
        }
    }

    if (targetComponent != nullptr)
    {
        try
        {
            graph->connect(connectionSource, targetComponent->getId());
            graph->prepare();
            refreshGraph(true);
        }
        catch (const std::exception& e)
        {
            juce::String message = tr("graph.error.connect.body").replace("%1", juce::String(e.what()));
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                                   tr("graph.error.connect.title"),
                                                   message);
        }
    }

    cancelConnectionDrag();
}

void GraphView::cancelConnectionDrag()
{
    isDraggingConnection = false;
    connectionSource = {};
    repaint();
}

void GraphView::showNodeContextMenu(NodeId id, juce::Point<int> screenPosition)
{
    if (id.isNull() || ! graph)
        return;

    const auto* component = findNodeComponent(id);
    const bool supportsSettings = nodeSupportsSettings(id);

    juce::PopupMenu menu;
    enum NodeMenuAction
    {
        openSettingsId = 1,
        clearOutgoingId,
        clearIncomingId,
        resetPositionId,
        deleteNodeId
    };

    if (supportsSettings)
    {
        menu.addItem(openSettingsId, tr("graph.context.openPluginSettings"));
        menu.addSeparator();
    }

    menu.addItem(clearOutgoingId, tr("graph.context.clearOutgoing"));
    menu.addItem(clearIncomingId, tr("graph.context.clearIncoming"));
    menu.addSeparator();
    menu.addItem(resetPositionId, tr("graph.context.resetPosition"));

    const bool canDelete = component != nullptr
                           && component->getRole() != NodeComponent::Role::Input
                           && component->getRole() != NodeComponent::Role::Output;
    menu.addItem(deleteNodeId, tr("graph.context.delete"), canDelete);

    menu.showMenuAsync(juce::PopupMenu::Options().withTargetScreenArea({ screenPosition.x, screenPosition.y, 1, 1 }),
                       [this, id](int result)
                       {
                           switch (result)
                           {
                               case openSettingsId:
                               {
                                   static_cast<void>(openNodeSettings(id));
                                   break;
                               }
                               case clearOutgoingId: clearConnectionsFrom(id); break;
                               case clearIncomingId: clearConnectionsTo(id); break;
                               case resetPositionId:
                               {
                                   nodePositions.erase(id.toString().toStdString());
                                   refreshGraph(false);
                                   break;
                               }
                               case deleteNodeId:
                               {
                                   selectedNode = id;
                                   deleteSelectedNode();
                                   break;
                               }
                               default:
                                   break;
                           }
                       });
}

void GraphView::drawConnections(juce::Graphics& g)
{
    if (! graph)
        return;

    auto connections = graph->getConnections();

    g.setColour(juce::Colours::orange.withAlpha(0.85f));

    for (const auto& connection : connections)
    {
        const auto* from = findNodeComponent(connection.first);
        const auto* to = findNodeComponent(connection.second);

        if (from == nullptr || to == nullptr)
            continue;

        const auto start = connectorScreenPosition(*from, true);
        const auto end = connectorScreenPosition(*to, false);

        juce::Path path;
        path.startNewSubPath(start);
        const auto controlOffset = std::max(40.0f, std::abs(end.x - start.x) / 2.0f);
        path.cubicTo({ start.x + controlOffset, start.y },
                     { end.x - controlOffset, end.y },
                     end);

        g.strokePath(path, juce::PathStrokeType(2.4f));
    }

    if (isDraggingConnection)
    {
        if (auto* sourceComponent = findNodeComponent(connectionSource))
        {
            const auto start = connectorScreenPosition(*sourceComponent, true);
            juce::Path preview;
            preview.startNewSubPath(start);
            const auto controlOffset = std::max(40.0f, std::abs(connectionDragPoint.x - start.x) / 2.0f);
            preview.cubicTo({ start.x + controlOffset, start.y },
                            { connectionDragPoint.x - controlOffset, connectionDragPoint.y },
                            connectionDragPoint);

            g.setColour(juce::Colours::white.withAlpha(0.6f));
            g.strokePath(preview, juce::PathStrokeType(1.8f, juce::PathStrokeType::beveled, juce::PathStrokeType::rounded));
        }
    }
}

void GraphView::clearConnectionsFrom(NodeId id)
{
    if (! graph)
        return;

    auto connections = graph->getConnections();
    for (const auto& connection : connections)
    {
        if (connection.first == id)
            graph->disconnect(connection.first, connection.second);
    }

    try
    {
        graph->prepare();
    }
    catch (const std::exception& e)
    {
        juce::Logger::writeToLog("Failed to prepare after clearing connections: " + juce::String(e.what()));
    }

    refreshGraph(true);
}

void GraphView::clearConnectionsTo(NodeId id)
{
    if (! graph)
        return;

    auto connections = graph->getConnections();
    for (const auto& connection : connections)
    {
        if (connection.second == id)
            graph->disconnect(connection.first, connection.second);
    }

    try
    {
        graph->prepare();
    }
    catch (const std::exception& e)
    {
        juce::Logger::writeToLog("Failed to prepare after clearing incoming connections: " + juce::String(e.what()));
    }

    refreshGraph(true);
}

GraphView::NodeComponent* GraphView::findNodeComponent(NodeId id) const
{
    const auto key = id.toString().toStdString();
    const auto it = nodeLookup.find(key);
    if (it == nodeLookup.end())
        return nullptr;
    return it->second;
}

void GraphView::selectNode(NodeId id)
{
    if (id.isNull())
    {
        deselectAll();
        return;
    }

    if (selectedNode == id)
        return;

    const auto key = id.toString().toStdString();
    if (nodeLookup.find(key) == nodeLookup.end())
        return;

    selectedNode = id;
    updateSelectionVisuals();
    repaint();
}

void GraphView::updateSelectionVisuals()
{
    for (const auto& component : nodeComponents)
    {
        if (component == nullptr)
            continue;
        component->setSelected(! selectedNode.isNull() && component->getId() == selectedNode);
    }
}

void GraphView::deleteSelectedNode()
{
    if (! graph || selectedNode.isNull())
        return;

    auto* component = findNodeComponent(selectedNode);
    if (component == nullptr)
        return;

    const auto role = component->getRole();
    if (role == NodeComponent::Role::Input || role == NodeComponent::Role::Output)
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::InfoIcon,
                                               tr("graph.error.delete.title"),
                                               tr("graph.error.delete.cannot"));
        return;
    }

    const auto key = selectedNode.toString().toStdString();

    auto connections = graph->getConnections();
    // Bridge the graph around the deleted node: for every incoming edge
    // A->B and outgoing edge B->C, add A->C so the chain stays connected.
    // This is the "delete a middle plugin without breaking the path" behaviour
    // the user asked for. We only bridge across simple predecessors/successors;
    // the existing disconnect still clears any edges touching the node.
    std::vector<std::pair<NodeId, NodeId>> incoming;
    std::vector<NodeId> outgoing;
    for (const auto& connection : connections)
    {
        if (connection.second == selectedNode)
            incoming.emplace_back(connection.first, selectedNode);
        else if (connection.first == selectedNode)
            outgoing.push_back(connection.second);
    }

    for (const auto& in : incoming)
    {
        for (const auto& out : outgoing)
        {
            if (in.first == out)
                continue;
            try
            {
                graph->connect(in.first, out);
            }
            catch (const std::exception&)
            {
                // A cycle or duplicate would throw; ignore and keep going.
            }
        }
    }

    // Now remove every edge that touches the node, including the original
    // incoming/outgoing ones (the bridge edges we added above do not touch
    // the deleted node and survive).
    for (const auto& connection : connections)
    {
        if (connection.first == selectedNode || connection.second == selectedNode)
            graph->disconnect(connection.first, connection.second);
    }

    try
    {
        graph->removeNode(selectedNode);
    }
    catch (const std::exception& e)
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               tr("graph.error.delete.title"),
                                               tr("graph.error.delete.failed").replace("%1", juce::String(e.what())));
        return;
    }

    nodePositions.erase(key);
    selectedNode = {};

    try
    {
        graph->prepare();
    }
    catch (const std::exception&)
    {
        // Allow the graph to recover on the next edit.
    }

    refreshGraph(true);
}

bool GraphView::nodeSupportsSettings(NodeId id) const
{
    if (id.isNull() || ! graph)
        return false;

   if (auto node = graph->getNode(id))
   {
       // VST nodes always have a settings panel. Built-in effect nodes are
       // editable when they expose parameters.
       if (dynamic_cast<host::graph::nodes::VstFxNode*>(node.get()) != nullptr)
           return true;
       return ! node->getParameters().empty();
   }

   return false;
}

bool GraphView::openNodeSettings(NodeId id)
{
    if (! nodeSupportsSettings(id))
        return false;

    if (onRequestNodeSettings)
    {
        onRequestNodeSettings(id);
        return true;
    }

    return false;
}

void GraphView::nudgeSelectedNode(juce::Point<float> delta)
{
    if (selectedNode.isNull())
        return;

    const auto key = selectedNode.toString().toStdString();
    if (auto it = nodePositions.find(key); it != nodePositions.end())
    {
        it->second += delta;
        it->second.x = std::max(0.0f, it->second.x);
        it->second.y = std::max(0.0f, it->second.y);
        updateComponentPositions();
        repaint();
    }
}

void GraphView::centerOnSelectedNode()
{
    if (selectedNode.isNull())
        return;

    const auto key = selectedNode.toString().toStdString();
    const auto it = nodePositions.find(key);
    if (it == nodePositions.end())
        return;

    const auto nodePosition = it->second;
    // Centre the node accounting for zoom: the visible world size is the pixel
    // size divided by the zoom factor.
    const float viewWorldW = static_cast<float>(getWidth()) / zoom_;
    const float viewWorldH = static_cast<float>(getHeight()) / zoom_;
    const float targetX = nodePosition.x - (viewWorldW - kNodeWidth) / 2.0f;
    const float targetY = nodePosition.y - (viewWorldH - kNodeHeight) / 2.0f;
    setViewOffset({ targetX, targetY });
}

void GraphView::setViewOffset(juce::Point<float> newOffset)
{
    // Allow the view to roam freely, including negative offsets, so the user
    // can scroll the canvas in any direction even when the content is smaller
    // than the viewport. We still clamp to a generous margin so nodes never
    // disappear completely off-screen with no way back. The visible size is
    // expressed in world units by dividing the pixel size by the zoom factor.
    const auto content = computeContentBounds();
    const float width = static_cast<float>(std::max(1, getWidth())) / zoom_;
    const float height = static_cast<float>(std::max(1, getHeight())) / zoom_;

    constexpr float kScrollMargin = 2000.0f;
    const float minX = content.getX() - kScrollMargin;
    const float maxX = std::max(minX, content.getRight() - width + kScrollMargin);
    const float minY = content.getY() - kScrollMargin;
    const float maxY = std::max(minY, content.getBottom() - height + kScrollMargin);

    viewOffset.x = juce::jlimit(minX, maxX, newOffset.x);
    viewOffset.y = juce::jlimit(minY, maxY, newOffset.y);

    updateComponentPositions();
    repaint();
}

void GraphView::panBy(juce::Point<float> delta)
{
    setViewOffset(viewOffset + delta);
}
void GraphView::setZoom(float newZoom)
{
    // Clamp to a useful range: 25%..400%. Keeps the canvas readable and
    // prevents transforms from collapsing nodes to nothing or overflowing.
    const float clamped = juce::jlimit(0.25f, 4.0f, newZoom);
    if (std::abs(clamped - zoom_) < 0.001f)
        return;

    zoom_ = clamped;
    updateComponentPositions();
    repaint();
}

void GraphView::zoomAt(juce::Point<float> screenAnchor, float newZoom)
{
    const float clamped = juce::jlimit(0.25f, 4.0f, newZoom);
    if (std::abs(clamped - zoom_) < 0.001f)
        return;

    // Keep the world point under the cursor stationary: solve for the new
    // viewOffset such that screenToWorld(screenAnchor) is unchanged.
    const auto worldAnchor = screenToWorld(screenAnchor);
    zoom_ = clamped;
    viewOffset = worldAnchor - screenAnchor / zoom_;
    updateComponentPositions();
    repaint();
}
void GraphView::mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel)
{
    // Ctrl + scroll zooms toward the cursor. Without Ctrl, the wheel pans the
    // canvas (vertical by default, horizontal with Shift or a horizontal wheel).
    if (event.mods.isCtrlDown())
    {
        const float factor = wheel.deltaY > 0.0f ? 1.1f : (wheel.deltaY < 0.0f ? 1.0f / 1.1f : 1.0f);
        if (wheel.isSmooth)
        {
            // Trackpads deliver small fractional deltas; amplify so each
            // gesture produces a visible step.
            const float amplified = 1.0f + wheel.deltaY * 4.0f;
            zoomAt(event.position, zoom_ * amplified);
        }
        else
        {
            zoomAt(event.position, zoom_ * factor);
        }
        return;
    }

    // Two-finger / trackpad horizontal deltas arrive in wheel.deltaX. A mouse
    // with a horizontal wheel also surfaces here. Shift converts a vertical
    // wheel into horizontal scrolling, matching common DAW/host conventions.
    float dx = 0.0f;
    float dy = 0.0f;

    const float speed = 64.0f;
    if (wheel.isSmooth)
    {
        dx = wheel.deltaX * speed * 4.0f;
        dy = wheel.deltaY * speed * 4.0f;
    }
    else
    {
        dy = wheel.deltaY * speed;
        dx = wheel.deltaX * speed;
    }

    if (event.mods.isShiftDown())
    {
        dx += dy;
        dy = 0.0f;
    }

    if (dx != 0.0f || dy != 0.0f)
        panBy({ -dx, -dy });
}

void GraphView::drawScrollIndicators(juce::Graphics& g)
{
    // Lightweight scroll indicators drawn over the canvas. They show whether
    // there is content beyond the visible edges and double as the scrollbar the
    // user requested. The knob position reflects the current viewOffset within
    // the scrollable range.
    const auto content = computeContentBounds();
    const float viewW = static_cast<float>(std::max(1, getWidth()));
    const float viewH = static_cast<float>(std::max(1, getHeight()));

    constexpr float kMargin = 2000.0f;
    const float totalW = content.getWidth() + kMargin * 2.0f;
    const float totalH = content.getHeight() + kMargin * 2.0f;
    const float originX = content.getX() - kMargin;
    const float originY = content.getY() - kMargin;

    const bool showH = totalW > viewW;
    const bool showV = totalH > viewH;
    if (! showH && ! showV)
        return;

    const float trackSize = 10.0f;
    const float corner = 4.0f;

    if (showH)
    {
        const auto track = juce::Rectangle<float>(0.0f, viewH - trackSize, viewW, trackSize);
        g.setColour(juce::Colours::black.withAlpha(0.45f));
        g.fillRoundedRectangle(track, corner);

        const float t = juce::jlimit(0.0f, 1.0f, (viewOffset.x - originX) / juce::jmax(1.0f, totalW - viewW));
        const float knobW = juce::jmax(40.0f, viewW * (viewW / juce::jmax(1.0f, totalW)));
        juce::Rectangle<float> knob(t * (viewW - knobW), viewH - trackSize, knobW, trackSize);
        g.setColour(juce::Colours::orange.withAlpha(0.8f));
        g.fillRoundedRectangle(knob.reduced(1.0f), corner - 1.0f);
    }

    if (showV)
    {
        const auto track = juce::Rectangle<float>(viewW - trackSize, 0.0f, trackSize, viewH);
        g.setColour(juce::Colours::black.withAlpha(0.45f));
        g.fillRoundedRectangle(track, corner);

        const float t = juce::jlimit(0.0f, 1.0f, (viewOffset.y - originY) / juce::jmax(1.0f, totalH - viewH));
        const float knobH = juce::jmax(40.0f, viewH * (viewH / juce::jmax(1.0f, totalH)));
        juce::Rectangle<float> knob(viewW - trackSize, t * (viewH - knobH), trackSize, knobH);
        g.setColour(juce::Colours::orange.withAlpha(0.8f));
        g.fillRoundedRectangle(knob.reduced(1.0f), corner - 1.0f);
    }
}

juce::Rectangle<float> GraphView::computeContentBounds() const
{
    if (nodePositions.empty())
        return { 0.0f, 0.0f, static_cast<float>(getWidth()), static_cast<float>(getHeight()) };

    float minX = std::numeric_limits<float>::max();
    float minY = std::numeric_limits<float>::max();
    float maxX = 0.0f;
    float maxY = 0.0f;

    for (const auto& entry : nodePositions)
    {
        const auto& pos = entry.second;
        minX = std::min(minX, pos.x);
        minY = std::min(minY, pos.y);
        maxX = std::max(maxX, pos.x + kNodeWidth);
        maxY = std::max(maxY, pos.y + kNodeHeight);
    }

    if (minX == std::numeric_limits<float>::max() || minY == std::numeric_limits<float>::max())
        return { 0.0f, 0.0f, kNodeWidth, kNodeHeight };

    const float width = std::max(kNodeWidth, maxX - minX);
    const float height = std::max(kNodeHeight, maxY - minY);
    return { minX, minY, width, height };
}
juce::Point<float> GraphView::worldToScreen(juce::Point<float> world) const
{
    return (world - viewOffset) * zoom_;
}

juce::Point<float> GraphView::screenToWorld(juce::Point<float> screen) const
{
    return screen / zoom_ + viewOffset;
}

juce::Point<float> GraphView::connectorScreenPosition(const NodeComponent& node, bool output) const
{
    // The node component is placed at the un-zoomed view position and scaled via
    // setTransform, so its connector helpers return parent-space (pre-zoom)
    // coordinates. Multiply by zoom_ to land in screen space for drawing and
    // hit testing.
    const auto p = output ? node.getOutputConnectorPosition() : node.getInputConnectorPosition();
    return p * zoom_;
}

} // namespace host::gui
