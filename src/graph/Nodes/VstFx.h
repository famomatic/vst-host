#pragma once

#include "graph/Node.h"
#include "host/PluginHost.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace host::graph::nodes
{
    class VstFxNode : public Node
    {
    public:
        VstFxNode(std::unique_ptr<host::plugin::PluginInstance> instance,
                  std::string pluginName = {},
                  std::optional<host::plugin::PluginInfo> pluginInfo = std::nullopt);
        ~VstFxNode() override = default;

        void setBypassed(bool shouldBypass) noexcept override { bypassed_.store(shouldBypass); }
        [[nodiscard]] bool isBypassed() const noexcept override { return bypassed_.load(); }

        void prepare(double sampleRate, int blockSize) override;
       void process(ProcessContext& ctx) override;
       int latencySamples() const noexcept override;
       std::string name() const override;
        int inputChannelCount() const override;
        int outputChannelCount() const override;
        void setDisplayName(std::string newName);

        [[nodiscard]] host::plugin::PluginInstance* plugin() const noexcept { return instance_.get(); }
        void setPluginInfo(host::plugin::PluginInfo info);

        // State blob read from a saved project for a plug-in that failed to
        // load. Kept so saving the session again does not erase its settings.
        void setPreservedState(std::vector<std::uint8_t> state) { preservedState_ = std::move(state); }
        [[nodiscard]] const std::vector<std::uint8_t>& preservedState() const noexcept { return preservedState_; }
        [[nodiscard]] const std::optional<host::plugin::PluginInfo>& pluginInfo() const noexcept { return pluginInfo_; }

    private:
        std::unique_ptr<host::plugin::PluginInstance> instance_;
        std::atomic<bool> bypassed_ { false };
        std::string pluginName_;
        int preparedBlockSize_ { 0 };
        double preparedSampleRate_ { 0.0 };
        std::optional<host::plugin::PluginInfo> pluginInfo_;
        std::vector<std::uint8_t> preservedState_;
    };
}
