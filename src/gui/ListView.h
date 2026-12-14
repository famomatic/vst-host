#pragma once

#include <juce_gui_extra/juce_gui_extra.h>

#include <functional>
#include <memory>
#include <vector>

#include "graph/GraphEngine.h"

namespace host::gui
{
    // Simple-mode editor: shows the graph as one serial chain
    // (Audio In -> effects -> Audio Out) that can be reordered, bypassed and
    // edited row by row. Works on the same GraphEngine as GraphView; a graph
    // that is not a plain chain (parallel branches, strays) is reported and
    // left to the graph view.
    class ListView : public juce::Component,
                     private juce::Timer
    {
    public:
        using NodeId = host::graph::GraphEngine::NodeId;

        ListView();
        ~ListView() override;

        void setGraph(std::shared_ptr<host::graph::GraphEngine> graphEngine);
        // Rebuilds the rows from the graph's current state.
        void refresh();

        void setOnRequestNodeSettings(std::function<void(NodeId)> callback) { onRequestNodeSettings = std::move(callback); }
        void setOnRequestAddNode(std::function<void(const std::string&)> callback) { onRequestAddNode = std::move(callback); }
        // Called after this view rewired or removed nodes, so other views can refresh.
        void setOnGraphEdited(std::function<void()> callback) { onGraphEdited = std::move(callback); }
        void setOnRequestGraphView(std::function<void()> callback) { onRequestGraphView = std::move(callback); }

        void paint(juce::Graphics& g) override;
        void resized() override;

    private:
        class Row;
        void timerCallback() override;

        // Input -> ... -> Output order, or empty when the graph is not a plain chain.
        [[nodiscard]] std::vector<NodeId> extractChain() const;
        void rebuildRows();
        void moveNode(size_t index, int delta);
        void removeNode(size_t index);
        void applyChain(const std::vector<NodeId>& oldChain, const std::vector<NodeId>& newChain);
        void showAddMenu();
        void finishEdit();

        std::shared_ptr<host::graph::GraphEngine> graph_;
        std::vector<NodeId> chain_;
        bool linear_ { true };

        juce::Viewport viewport_;
        juce::Component rowsHolder_;
        juce::OwnedArray<Row> rows_;
        juce::TextButton addButton_;
        juce::TextButton graphViewButton_;
        juce::Label noticeLabel_;

        std::function<void(NodeId)> onRequestNodeSettings;
        std::function<void(const std::string&)> onRequestAddNode;
        std::function<void()> onGraphEdited;
        std::function<void()> onRequestGraphView;
    };
}
