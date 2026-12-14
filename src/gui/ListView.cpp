#include "gui/ListView.h"

#include <algorithm>
#include <exception>
#include <unordered_map>
#include <unordered_set>

#include "graph/NodeFactory.h"
#include "gui/LevelMeter.h"
#include "graph/Nodes/VstFx.h"
#include "util/Localization.h"

namespace host::gui
{
    using host::i18n::tr;

    namespace
    {
        constexpr int kRowHeight = 44;
        constexpr int kFooterHeight = 44;

        bool isStructural(const std::string& typeId)
        {
            return typeId == "AudioIn" || typeId == "AudioOut";
        }

        // Routing nodes (split/merge/mix/tap) only make sense in the graph view.
        bool isAddableInChain(const host::graph::NodeDescriptor& d)
        {
            return d.category != "Routing";
        }
    }

    class ListView::Row : public juce::Component
    {
    public:
        Row(ListView& ownerIn, size_t indexIn, NodeId idIn, const juce::String& title, bool movable, bool removable,
            bool hasSettings, bool isVst, bool bypassed, bool canUp, bool canDown)
            : owner(ownerIn), index(indexIn), id(idIn), titleText(title)
        {
            const auto setup = [this](juce::TextButton& b, const juce::String& text, bool enabled, std::function<void()> fn)
            {
                b.setButtonText(text);
                b.setEnabled(enabled);
                b.onClick = std::move(fn);
                addAndMakeVisible(b);
            };

            setup(upButton, tr("list.up"), movable && canUp, [this] { owner.moveNode(index, -1); });
            setup(downButton, tr("list.down"), movable && canDown, [this] { owner.moveNode(index, +1); });
            setup(settingsButton, tr("list.settings"), hasSettings, [this]
            {
                if (owner.onRequestNodeSettings)
                    owner.onRequestNodeSettings(id);
            });
            setup(removeButton, tr("list.remove"), removable, [this] { owner.removeNode(index); });

            if (isVst)
            {
                bypassToggle.setButtonText(tr("list.bypass"));
                bypassToggle.setToggleState(bypassed, juce::dontSendNotification);
                bypassToggle.onClick = [this]
                {
                    if (auto node = owner.graph_ ? owner.graph_->getNode(id) : nullptr)
                        if (auto* vst = dynamic_cast<host::graph::nodes::VstFxNode*>(node.get()))
                            vst->setBypassed(bypassToggle.getToggleState());
                };
                addAndMakeVisible(bypassToggle);
            }
        }

        [[nodiscard]] NodeId getId() const { return id; }
        void updateMeter(float l, float r)
        {
            if (meter.update(l, r))
                repaint(meterArea());
        }

        void paint(juce::Graphics& g) override
        {
            auto r = getLocalBounds().reduced(4, 3).toFloat();
            g.setColour(juce::Colour(0xff3a3a3a));
            g.fillRoundedRectangle(r, 5.0f);
            g.setColour(juce::Colours::white);
            g.setFont(juce::FontOptions().withHeight(15.0f));
            g.drawText(juce::String(static_cast<int>(index) + 1) + ".  " + titleText,
                       getLocalBounds().withTrimmedLeft(14).withTrimmedRight(buttonsWidth() + kMeterWidth + 8),
                       juce::Justification::centredLeft, true);
            meter.paint(g, meterArea());
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced(8, 7);
            removeButton.setBounds(r.removeFromRight(64));
            r.removeFromRight(4);
            settingsButton.setBounds(r.removeFromRight(72));
            r.removeFromRight(4);
            downButton.setBounds(r.removeFromRight(52));
            r.removeFromRight(4);
            upButton.setBounds(r.removeFromRight(52));
            r.removeFromRight(8);
            if (bypassToggle.isShowing() || bypassToggle.getParentComponent() == this)
                bypassToggle.setBounds(r.removeFromRight(84));
        }

    private:
        static constexpr int kMeterWidth = 120;
        [[nodiscard]] juce::Rectangle<int> meterArea() const
        {
            return { getWidth() - buttonsWidth() - kMeterWidth - 4, getHeight() / 2 - 8, kMeterWidth, 16 };
        }
        StereoMeter meter;
        int buttonsWidth() const { return 64 + 72 + 52 + 52 + 16 + 8 + 84 + 8; }

        ListView& owner;
        size_t index;
        NodeId id;
        juce::String titleText;
        juce::TextButton upButton, downButton, settingsButton, removeButton;
        juce::ToggleButton bypassToggle;
    };

    ListView::ListView()
    {
        addAndMakeVisible(viewport_);
        viewport_.setViewedComponent(&rowsHolder_, false);
        viewport_.setScrollBarsShown(true, false);

        addAndMakeVisible(addButton_);
        addButton_.onClick = [this] { showAddMenu(); };

        addChildComponent(graphViewButton_);
        graphViewButton_.onClick = [this]
        {
            if (onRequestGraphView)
                onRequestGraphView();
        };

        startTimerHz(30);

        addChildComponent(noticeLabel_);
        noticeLabel_.setJustificationType(juce::Justification::centred);
        noticeLabel_.setColour(juce::Label::textColourId, juce::Colours::orange);
    }

    ListView::~ListView()
    {
        stopTimer();
    }

    void ListView::timerCallback()
    {
        if (! graph_ || ! isShowing())
            return;
        for (auto* row : rows_)
        {
            float l = 0.0f, r = 0.0f;
            graph_->takeNodePeaks(row->getId(), l, r);
            row->updateMeter(l, r);
        }
    }

    void ListView::setGraph(std::shared_ptr<host::graph::GraphEngine> graphEngine)
    {
        graph_ = std::move(graphEngine);
        refresh();
    }

    void ListView::refresh()
    {
        chain_ = extractChain();
        linear_ = ! chain_.empty();
        rebuildRows();
    }

    std::vector<ListView::NodeId> ListView::extractChain() const
    {
        std::vector<NodeId> chain;
        if (! graph_)
            return chain;

        const auto inputId = graph_->getInputNode();
        const auto outputId = graph_->getOutputNode();
        if (inputId.isNull() || outputId.isNull())
            return chain;

        std::unordered_map<std::string, std::vector<NodeId>> next;
        std::unordered_map<std::string, int> incoming;
        for (const auto& c : graph_->getConnections())
        {
            next[c.first.toString().toStdString()].push_back(c.second);
            ++incoming[c.second.toString().toStdString()];
        }

        std::unordered_set<std::string> seen;
        auto current = inputId;
        for (;;)
        {
            const auto key = current.toString().toStdString();
            if (! seen.insert(key).second)
                return {};
            chain.push_back(current);
            if (current == outputId)
                break;

            const auto it = next.find(key);
            if (it == next.end() || it->second.size() != 1)
                return {};
            current = it->second.front();
            if (incoming[current.toString().toStdString()] != 1)
                return {};
        }

        // Every node of the graph must be on the chain.
        if (chain.size() != graph_->getNodeIds().size())
            return {};
        return chain;
    }

    void ListView::rebuildRows()
    {
        rows_.clear();
        rowsHolder_.removeAllChildren();

        const bool hasGraph = graph_ != nullptr;
        noticeLabel_.setVisible(hasGraph && ! linear_);
        graphViewButton_.setVisible(hasGraph && ! linear_);
        addButton_.setEnabled(hasGraph && linear_);
        addButton_.setButtonText(tr("list.add"));
        graphViewButton_.setButtonText(tr("list.openGraphView"));
        noticeLabel_.setText(tr("list.notLinear"), juce::dontSendNotification);

        if (linear_)
        {
            for (size_t i = 0; i < chain_.size(); ++i)
            {
                auto node = graph_->getNode(chain_[i]);
                const std::string typeId = node ? node->typeId() : std::string();
                const bool structural = isStructural(typeId);
                juce::String title = node ? juce::String(node->name()) : juce::String("?");

                const bool isVst = node && dynamic_cast<host::graph::nodes::VstFxNode*>(node.get()) != nullptr;
                const bool hasSettings = node && (isVst || ! node->getParameters().empty());
                const bool bypassed = isVst && static_cast<host::graph::nodes::VstFxNode*>(node.get())->isBypassed();
                const bool canUp = i >= 2;                      // index 0 is the input node
                const bool canDown = i + 2 < chain_.size();     // last is the output node

                auto* row = rows_.add(new Row(*this, i, chain_[i], title, ! structural, ! structural, hasSettings, isVst,
                                              bypassed, canUp, canDown));
                rowsHolder_.addAndMakeVisible(row);
            }
        }

        resized();
        repaint();
    }

    void ListView::paint(juce::Graphics& g)
    {
        g.fillAll(juce::Colours::darkgrey.darker(0.4f));
    }

    void ListView::resized()
    {
        auto area = getLocalBounds();

        if (! linear_ && graph_)
        {
            auto box = area.withSizeKeepingCentre(juce::jmin(520, area.getWidth() - 20), 110);
            noticeLabel_.setBounds(box.removeFromTop(60));
            graphViewButton_.setBounds(box.withSizeKeepingCentre(200, 30));
            viewport_.setBounds({});
            addButton_.setBounds({});
            return;
        }

        auto footer = area.removeFromBottom(kFooterHeight).reduced(10, 7);
        addButton_.setBounds(footer.removeFromLeft(200));
        viewport_.setBounds(area);

        const int width = juce::jmax(0, area.getWidth() - viewport_.getScrollBarThickness());
        rowsHolder_.setSize(width, juce::jmax(area.getHeight(), static_cast<int>(rows_.size()) * kRowHeight));
        for (int i = 0; i < rows_.size(); ++i)
            rows_[i]->setBounds(0, i * kRowHeight, width, kRowHeight);
    }

    void ListView::finishEdit()
    {
        if (graph_)
        {
            try
            {
                graph_->prepare();
            }
            catch (const std::exception&)
            {
                // Recovers on the next edit, same as the graph view.
            }
        }
        refresh();
        if (onGraphEdited)
            onGraphEdited();
    }

    void ListView::applyChain(const std::vector<NodeId>& oldChain, const std::vector<NodeId>& newChain)
    {
        for (size_t i = 0; i + 1 < oldChain.size(); ++i)
            graph_->disconnect(oldChain[i], oldChain[i + 1]);
        for (size_t i = 0; i + 1 < newChain.size(); ++i)
            graph_->connect(newChain[i], newChain[i + 1]);
    }

    void ListView::moveNode(size_t index, int delta)
    {
        if (! graph_ || ! linear_)
            return;
        const auto target = static_cast<long long>(index) + delta;
        if (index == 0 || index + 1 >= chain_.size() || target < 1 || target + 1 >= static_cast<long long>(chain_.size()))
            return;

        auto newChain = chain_;
        std::swap(newChain[index], newChain[static_cast<size_t>(target)]);
        try
        {
            applyChain(chain_, newChain);
        }
        catch (const std::exception&)
        {
        }
        finishEdit();
    }

    void ListView::removeNode(size_t index)
    {
        if (! graph_ || ! linear_ || index == 0 || index + 1 >= chain_.size())
            return;

        const auto id = chain_[index];
        try
        {
            graph_->disconnect(chain_[index - 1], id);
            graph_->disconnect(id, chain_[index + 1]);
            graph_->connect(chain_[index - 1], chain_[index + 1]);
            graph_->removeNode(id);
        }
        catch (const std::exception&)
        {
        }
        finishEdit();
    }

    void ListView::showAddMenu()
    {
        if (! onRequestAddNode)
            return;

        const auto& descriptors = host::graph::NodeFactory::getDescriptors();
        juce::PopupMenu menu;
        for (size_t i = 0; i < descriptors.size(); ++i)
            if (isAddableInChain(descriptors[i]))
                menu.addItem(static_cast<int>(i) + 1, descriptors[i].displayName);

        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&addButton_),
                           [this](int result)
                           {
                               const auto& d = host::graph::NodeFactory::getDescriptors();
                               if (result > 0 && static_cast<size_t>(result) <= d.size())
                                   onRequestAddNode(d[static_cast<size_t>(result) - 1].typeId);
                           });
    }
}
