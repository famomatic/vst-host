#include "graph/GraphEngine.h"

#include <algorithm>
#include <array>
#include <queue>
#include <stdexcept>

namespace host::graph
{
namespace
{
constexpr double defaultSampleRate = 48000.0;
constexpr int defaultBlockSize = 256;
constexpr int maxProcessChannels = 64;
} // namespace

std::string GraphEngine::toKey(const NodeId& id)
{
    return id.toString().toStdString();
}

void GraphEngine::waitForInFlightCallbacks() const
{
    std::unique_lock<std::mutex> lock(inFlightCallbackMutex_);
    inFlightCallbackCv_.wait(lock, [this]
    {
        return inFlightProcessCallbacks_.load(std::memory_order_acquire) == 0;
    });
}

void GraphEngine::suspendProcessingAndDrainUnlocked()
{
    processingSuspended_.store(true, std::memory_order_release);
    waitForInFlightCallbacks();
}

void GraphEngine::resumeProcessingUnlocked()
{
    processingSuspended_.store(false, std::memory_order_release);
}

void GraphEngine::invalidateRuntimeUnlocked()
{
    runtimeState_.store(nullptr, std::memory_order_release);
}

void GraphEngine::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    suspendProcessingAndDrainUnlocked();

    nodes_.clear();
    indexById_.clear();
    schedule_.clear();
    inputNode_ = {};
    outputNode_ = {};
    sampleRate_ = defaultSampleRate;
    blockSize_ = defaultBlockSize;
    invalidateRuntimeUnlocked();

    resumeProcessingUnlocked();
}

GraphEngine::NodeId GraphEngine::addNode(std::unique_ptr<Node> node)
{
    if (node == nullptr)
        throw std::invalid_argument("GraphEngine::addNode: node must not be null");

    std::lock_guard<std::mutex> lock(mutex_);
    return addNodeUnlocked(std::move(node), std::nullopt);
}

GraphEngine::NodeId GraphEngine::addNodeWithId(const NodeId& id, std::unique_ptr<Node> node)
{
    if (node == nullptr)
        throw std::invalid_argument("GraphEngine::addNodeWithId: node must not be null");

    std::lock_guard<std::mutex> lock(mutex_);
    return addNodeUnlocked(std::move(node), id);
}

GraphEngine::NodeId GraphEngine::addNodeUnlocked(std::unique_ptr<Node> node, std::optional<NodeId> requestedId)
{
    NodeId id;
    std::string key;

    if (requestedId.has_value())
    {
        id = requestedId.value();
        key = toKey(id);
        if (indexById_.find(key) != indexById_.end())
            throw std::invalid_argument("GraphEngine::addNodeWithId: id already exists");
    }
    else
    {
        id = NodeId();
        key = toKey(id);
        while (indexById_.find(key) != indexById_.end())
        {
            id = NodeId();
            key = toKey(id);
        }
    }

    NodeEntry entry;
    entry.id = id;
    entry.node = std::shared_ptr<Node>(std::move(node));

    indexById_[key] = nodes_.size();
    nodes_.push_back(std::move(entry));
    invalidateRuntimeUnlocked();

    return id;
}

std::shared_ptr<Node> GraphEngine::getNode(const NodeId& id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return getNodeUnlocked(id);
}

void GraphEngine::removeNode(NodeId id)
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (! hasNodeUnlocked(id))
        return;

    suspendProcessingAndDrainUnlocked();

    try
    {
        const auto key = toKey(id);
        const auto indexIt = indexById_.find(key);
        if (indexIt == indexById_.end())
        {
            resumeProcessingUnlocked();
            return;
        }

        const auto index = indexIt->second;
        if (index >= nodes_.size())
        {
            resumeProcessingUnlocked();
            return;
        }

        for (auto& entry : nodes_)
        {
            auto& outputs = entry.outputs;
            outputs.erase(std::remove(outputs.begin(), outputs.end(), id), outputs.end());
        }

        nodes_.erase(nodes_.begin() + static_cast<std::ptrdiff_t>(index));
        indexById_.erase(indexIt);

        // Decrement indices that pointed past the removed node so the map
        // stays consistent without an O(n) full rebuild.
        for (auto& idxEntry : indexById_)
        {
            if (idxEntry.second > index)
                idxEntry.second -= 1;
        }

        if (inputNode_ == id)
            inputNode_ = {};
        if (outputNode_ == id)
            outputNode_ = {};

        invalidateRuntimeUnlocked();
        resumeProcessingUnlocked();
    }
    catch (...)
    {
        resumeProcessingUnlocked();
        throw;
    }
}

void GraphEngine::setIO(NodeId inputNode, NodeId outputNode)
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (! hasNodeUnlocked(inputNode) || ! hasNodeUnlocked(outputNode))
        throw std::invalid_argument("GraphEngine::setIO: invalid node id");

    inputNode_ = inputNode;
    outputNode_ = outputNode;
    invalidateRuntimeUnlocked();
}

void GraphEngine::connect(NodeId from, NodeId to)
{
    if (from == to)
        throw std::invalid_argument("GraphEngine::connect: cannot connect node to itself");

    std::lock_guard<std::mutex> lock(mutex_);

    if (! hasNodeUnlocked(from) || ! hasNodeUnlocked(to))
        throw std::invalid_argument("GraphEngine::connect: invalid node id");

    const auto fromKey = toKey(from);
    const auto fromIndex = indexById_.at(fromKey);
    auto& outputs = nodes_[fromIndex].outputs;

    const bool alreadyConnected = std::any_of(outputs.begin(), outputs.end(),
                                              [&to](const NodeId& existing) { return existing == to; });
    if (! alreadyConnected)
        outputs.push_back(to);

    invalidateRuntimeUnlocked();
}

void GraphEngine::disconnect(NodeId from, NodeId to)
{
    if (from == to)
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    if (! hasNodeUnlocked(from) || ! hasNodeUnlocked(to))
        return;

    const auto fromKey = toKey(from);
    const auto fromIndex = indexById_.at(fromKey);
    auto& outputs = nodes_[fromIndex].outputs;

    const auto newEnd = std::remove(outputs.begin(), outputs.end(), to);
    if (newEnd != outputs.end())
    {
        outputs.erase(newEnd, outputs.end());
        invalidateRuntimeUnlocked();
    }
}

void GraphEngine::setEngineFormat(double sampleRate, int blockSize)
{
    std::lock_guard<std::mutex> lock(mutex_);

    sampleRate_ = (sampleRate > 0.0) ? sampleRate : defaultSampleRate;
    blockSize_ = (blockSize > 0) ? blockSize : defaultBlockSize;
    invalidateRuntimeUnlocked();
}

void GraphEngine::setPdcEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (pdcEnabled_ == enabled)
        return;
    pdcEnabled_ = enabled;
    invalidateRuntimeUnlocked();
}

void GraphEngine::prepare()
{
    std::unique_lock<std::mutex> lock(mutex_);
    suspendProcessingAndDrainUnlocked();

    try
    {
        buildScheduleUnlocked();

        if (schedule_.empty())
        {
            invalidateRuntimeUnlocked();
            resumeProcessingUnlocked();
            return;
        }

        std::vector<std::shared_ptr<Node>> nodesToPrepare;
        nodesToPrepare.reserve(schedule_.size());
        for (const auto& id : schedule_)
        {
            if (auto node = getNodeUnlocked(id))
                nodesToPrepare.push_back(std::move(node));
        }
        const double prepareRate = sampleRate_;
        const int prepareBlock = blockSize_;

        // Plugin prepareToPlay may need the message thread (JUCE's VST3 wrapper
        // takes a MessageManagerLock). Holding mutex_ across it deadlocks with
        // the UI thread, which reads the graph (getConnections) while painting.
        // Audio stays suspended meanwhile, so releasing the lock is safe here.
        lock.unlock();
        try
        {
            for (const auto& node : nodesToPrepare)
                node->prepare(prepareRate, prepareBlock);
        }
        catch (...)
        {
            lock.lock();
            throw; // handled by the outer catch, which needs the lock
        }
        lock.lock();

        auto runtime = std::make_shared<RuntimeState>();
        runtime->sampleRate = sampleRate_;
        runtime->blockSize = blockSize_;
        runtime->nodes.reserve(schedule_.size());
        runtime->indexByNodeId.reserve(schedule_.size());

        for (const auto& id : schedule_)
        {
            auto node = getNodeUnlocked(id);
            if (! node)
                continue;

            RuntimeNode runtimeNode;
            runtimeNode.id = id;
            runtimeNode.node = std::move(node);
            runtimeNode.receivesHostInput = (! inputNode_.isNull() && id == inputNode_);
            runtimeNode.buffer.setSize(maxProcessChannels, std::max(1, blockSize_), false, false, true);
            runtimeNode.inputBuffer.setSize(maxProcessChannels, std::max(1, blockSize_), false, false, true);
            runtimeNode.buffer.clear();
            runtimeNode.inputBuffer.clear();

            const auto runtimeIndex = runtime->nodes.size();
            runtime->indexByNodeId[toKey(id)] = runtimeIndex;
            runtime->nodes.push_back(std::move(runtimeNode));
        }
        runtime->peaks = std::make_unique<std::atomic<float>[]>(runtime->nodes.size() * 2); // zero-initialised

        for (const auto& entry : nodes_)
        {
            const auto targetRuntimeIt = runtime->indexByNodeId.find(toKey(entry.id));
            if (targetRuntimeIt == runtime->indexByNodeId.end())
                continue;

            auto& targetRuntimeNode = runtime->nodes[targetRuntimeIt->second];
            for (const auto& sourceEntry : nodes_)
            {
                const auto hasEdge = std::any_of(sourceEntry.outputs.begin(), sourceEntry.outputs.end(),
                                                 [&entry](const NodeId& target) { return target == entry.id; });
                if (! hasEdge)
                    continue;

                const auto sourceRuntimeIt = runtime->indexByNodeId.find(toKey(sourceEntry.id));
                if (sourceRuntimeIt != runtime->indexByNodeId.end())
                {
                    InputEdge edge;
                    edge.source = sourceRuntimeIt->second;
                    targetRuntimeNode.inputs.push_back(std::move(edge));
                }
            }
        }

        if (! outputNode_.isNull())
        {
            const auto outputRuntimeIt = runtime->indexByNodeId.find(toKey(outputNode_));
            if (outputRuntimeIt != runtime->indexByNodeId.end())
            {
                runtime->hasOutputNode = true;
                runtime->outputNodeIndex = outputRuntimeIt->second;
            }
        }

        if (! runtime->hasOutputNode && ! runtime->nodes.empty())
        {
            runtime->hasOutputNode = true;
            runtime->outputNodeIndex = runtime->nodes.size() - 1;
        }

        // Plugin Delay Compensation: walk the topologically-sorted schedule and
        // compute the latency accumulated along every path. Where several
        // branches meet at a node, the branches that arrive early are delayed
        // (per edge) by the difference to the slowest one, so they stay
        // sample-aligned. Nodes with a single input are never delayed.
        runtime->pdcEnabled = pdcEnabled_;
        {
            constexpr int kMaxPdcChannels = 8;
            std::vector<int> pathLatency(runtime->nodes.size(), 0);
            for (size_t i = 0; i < runtime->nodes.size(); ++i)
            {
                auto& rn = runtime->nodes[i];
                int maxUpstream = 0;
                for (const auto& edge : rn.inputs)
                {
                    if (edge.source < pathLatency.size())
                        maxUpstream = std::max(maxUpstream, pathLatency[edge.source]);
                }

                if (pdcEnabled_)
                {
                    for (auto& edge : rn.inputs)
                    {
                        const int sourceLatency = edge.source < pathLatency.size() ? pathLatency[edge.source] : 0;
                        edge.delaySamples = std::max(0, maxUpstream - sourceLatency);
                        if (edge.delaySamples > 0)
                        {
                            edge.ring.setSize(kMaxPdcChannels, edge.delaySamples, false, false, true);
                            edge.ring.clear();
                            edge.writePos = 0;
                        }
                    }
                }

                const int selfLatency = rn.node ? rn.node->latencySamples() : 0;
                pathLatency[i] = maxUpstream + std::max(0, selfLatency);
            }

            latencySamples_.store(runtime->hasOutputNode && runtime->outputNodeIndex < pathLatency.size()
                                      ? pathLatency[runtime->outputNodeIndex]
                                      : 0);
        }

        runtimeState_.store(std::move(runtime), std::memory_order_release);
        resumeProcessingUnlocked();
    }
    catch (...)
    {
        invalidateRuntimeUnlocked();
        resumeProcessingUnlocked();
        throw;
    }
}

void GraphEngine::takeNodePeaks(const NodeId& id, float& left, float& right) noexcept
{
    left = right = 0.0f;
    auto runtime = runtimeState_.load(std::memory_order_acquire);
    if (! runtime || ! runtime->peaks)
        return;
    const auto it = runtime->indexByNodeId.find(toKey(id));
    if (it == runtime->indexByNodeId.end())
        return;
    left = runtime->peaks[it->second * 2].exchange(0.0f, std::memory_order_relaxed);
    right = runtime->peaks[it->second * 2 + 1].exchange(0.0f, std::memory_order_relaxed);
}

int GraphEngine::process(juce::AudioBuffer<float>& buffer, const std::uint64_t* hostTimeNs)
{
    if (processingSuspended_.load(std::memory_order_acquire))
    {
        buffer.clear();
        return 0;
    }

    inFlightProcessCallbacks_.fetch_add(1, std::memory_order_acq_rel);
    const auto releaseInFlightCallback = [this]()
    {
        const int previous = inFlightProcessCallbacks_.fetch_sub(1, std::memory_order_acq_rel);
        if (previous <= 1)
            inFlightCallbackCv_.notify_all();
    };
    struct InFlightScopeExit
    {
        explicit InFlightScopeExit(const decltype(releaseInFlightCallback)& fnIn)
            : fn(fnIn)
        {
        }

        ~InFlightScopeExit()
        {
            fn();
        }

        const decltype(releaseInFlightCallback)& fn;
    } inFlightScopeExit(releaseInFlightCallback);

    if (processingSuspended_.load(std::memory_order_acquire))
    {
        buffer.clear();
        return 0;
    }

    auto runtime = runtimeState_.load(std::memory_order_acquire);
    if (! runtime || runtime->nodes.empty() || ! runtime->hasOutputNode)
    {
        buffer.clear();
        return 0;
    }

    const int numChannels = buffer.getNumChannels();
    const int numSamples = buffer.getNumSamples();
    if (numChannels <= 0 || numSamples <= 0)
        return 0;

    if (numChannels > maxProcessChannels)
    {
        buffer.clear();
        return 0;
    }

    if (numSamples > runtime->blockSize)
    {
        buffer.clear();
        return 0;
    }

    std::array<float*, static_cast<size_t>(maxProcessChannels)> inPointers {};
    std::array<float*, static_cast<size_t>(maxProcessChannels)> outPointers {};

    for (auto& runtimeNode : runtime->nodes)
    {
        // Resolve the node's actual channel configuration. Nodes reporting 0
        // are channel-agnostic and inherit the host bus width.
        int nodeInputs = runtimeNode.node ? runtimeNode.node->inputChannelCount() : 0;
        int nodeOutputs = runtimeNode.node ? runtimeNode.node->outputChannelCount() : 0;
        if (nodeInputs <= 0)
            nodeInputs = numChannels;
        if (nodeOutputs <= 0)
            nodeOutputs = numChannels;
        nodeInputs = std::min(nodeInputs, numChannels);
        nodeOutputs = std::min(nodeOutputs, numChannels);
        runtimeNode.numInputChannels = nodeInputs;
        runtimeNode.numOutputChannels = nodeOutputs;

        runtimeNode.buffer.clear();
        runtimeNode.inputBuffer.clear();

        // Populate the node's input buffer from upstream sources (or the host
        // bus for the input node). Sources are summed so parallel paths mix;
        // an edge with a PDC delay passes through its own ring buffer first.
        if (runtimeNode.inputs.empty())
        {
            if (runtimeNode.receivesHostInput)
            {
                for (int ch = 0; ch < nodeInputs; ++ch)
                {
                    const auto* source = buffer.getReadPointer(ch);
                    auto* dest = runtimeNode.inputBuffer.getWritePointer(ch);
                    if (source != nullptr && dest != nullptr)
                        juce::FloatVectorOperations::copy(dest, source, numSamples);
                }
            }
        }
        else
        {
            for (auto& edge : runtimeNode.inputs)
            {
                if (edge.source >= runtime->nodes.size())
                    continue;

                const auto& sourceNode = runtime->nodes[edge.source];
                const int sourceChannels = sourceNode.numOutputChannels > 0
                                                ? sourceNode.numOutputChannels
                                                : numChannels;
                const int channelsToMix = std::min(sourceChannels, nodeInputs);
                const bool delayed = runtime->pdcEnabled && edge.delaySamples > 0;

                for (int ch = 0; ch < channelsToMix; ++ch)
                {
                    const auto* source = sourceNode.buffer.getReadPointer(ch);
                    auto* dest = runtimeNode.inputBuffer.getWritePointer(ch);
                    if (source == nullptr || dest == nullptr)
                        continue;

                    if (delayed && ch < edge.ring.getNumChannels())
                    {
                        // Every channel starts from the same write position;
                        // the shared position advances once, after the loop.
                        auto* ring = edge.ring.getWritePointer(ch);
                        const int delay = edge.delaySamples;
                        int w = edge.writePos;
                        for (int s = 0; s < numSamples; ++s)
                        {
                            dest[s] += ring[w];
                            ring[w] = source[s];
                            if (++w >= delay)
                                w = 0;
                        }
                    }
                    else
                    {
                        juce::FloatVectorOperations::add(dest, source, numSamples);
                    }
                }

                if (delayed)
                    edge.writePos = (edge.writePos + numSamples) % edge.delaySamples;
            }
        }

        for (int ch = 0; ch < nodeInputs; ++ch)
            inPointers[static_cast<size_t>(ch)] = runtimeNode.inputBuffer.getWritePointer(ch);
        for (int ch = 0; ch < nodeOutputs; ++ch)
            outPointers[static_cast<size_t>(ch)] = runtimeNode.buffer.getWritePointer(ch);

        ProcessContext context {
            runtimeNode.buffer,
            inPointers.data(),
            outPointers.data(),
            nodeInputs,
            nodeOutputs,
            runtime->sampleRate,
            runtime->blockSize,
            numSamples,
            hostTimeNs
        };

        if (runtimeNode.node != nullptr)
        {
            if (runtimeNode.node->isBypassed())
            {
                // Bypassed: forward input to output (channel-wrapped, silence if no input).
                for (int ch = 0; ch < nodeOutputs; ++ch)
                {
                    float* dest = outPointers[static_cast<size_t>(ch)];
                    if (dest == nullptr)
                        continue;
                    const float* src = nodeInputs > 0 ? inPointers[static_cast<size_t>(ch % nodeInputs)] : nullptr;
                    if (src != nullptr)
                        juce::FloatVectorOperations::copy(dest, src, numSamples);
                    else
                        juce::FloatVectorOperations::clear(dest, numSamples);
                }
            }
            else
            {
                runtimeNode.node->process(context);
            }
        }

        if (runtime->peaks)
        {
            const size_t slot = static_cast<size_t>(&runtimeNode - runtime->nodes.data()) * 2;
            const float l = runtimeNode.buffer.getMagnitude(0, 0, numSamples);
            const float r = nodeOutputs > 1 ? runtimeNode.buffer.getMagnitude(1, 0, numSamples) : l; // mono: same on both bars
            if (l > runtime->peaks[slot].load(std::memory_order_relaxed))
                runtime->peaks[slot].store(l, std::memory_order_relaxed);
            if (r > runtime->peaks[slot + 1].load(std::memory_order_relaxed))
                runtime->peaks[slot + 1].store(r, std::memory_order_relaxed);
        }
    }

    if (runtime->outputNodeIndex >= runtime->nodes.size())
    {
        buffer.clear();
        return 0;
    }

    const auto& outputBuffer = runtime->nodes[runtime->outputNodeIndex].buffer;
    for (int ch = 0; ch < numChannels; ++ch)
    {
        auto* dest = buffer.getWritePointer(ch);
        const auto* src = outputBuffer.getReadPointer(ch);
        if (dest == nullptr || src == nullptr)
            continue;

        juce::FloatVectorOperations::copy(dest, src, numSamples);
    }

    return buffer.getNumSamples();
}

std::vector<GraphEngine::NodeId> GraphEngine::getSchedule() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return schedule_;
}

std::vector<GraphEngine::NodeId> GraphEngine::getNodeIds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<NodeId> ids;
    ids.reserve(nodes_.size());
    for (const auto& entry : nodes_)
        ids.push_back(entry.id);
    return ids;
}

std::vector<std::pair<GraphEngine::NodeId, GraphEngine::NodeId>> GraphEngine::getConnections() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<NodeId, NodeId>> connections;
    for (const auto& node : nodes_)
    {
        for (const auto& target : node.outputs)
            connections.emplace_back(node.id, target);
    }
    return connections;
}

GraphEngine::NodeId GraphEngine::getInputNode() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return inputNode_;
}

GraphEngine::NodeId GraphEngine::getOutputNode() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return outputNode_;
}

std::shared_ptr<Node> GraphEngine::getNodeUnlocked(const NodeId& id) const
{
    const auto key = toKey(id);
    const auto it = indexById_.find(key);
    if (it == indexById_.end())
        return {};

    const auto idx = it->second;
    if (idx >= nodes_.size())
        return {};

    return nodes_[idx].node;
}

bool GraphEngine::hasNodeUnlocked(const NodeId& id) const
{
    const auto key = toKey(id);
    return indexById_.find(key) != indexById_.end();
}

void GraphEngine::buildScheduleUnlocked()
{
    schedule_.clear();

    if (nodes_.empty())
        return;

    const size_t nodeCount = nodes_.size();
    std::vector<int> indegree(nodeCount, 0);

    for (const auto& entry : nodes_)
    {
        for (const auto& targetId : entry.outputs)
        {
            const auto key = toKey(targetId);
            const auto targetIt = indexById_.find(key);
            if (targetIt == indexById_.end())
                throw std::runtime_error("GraphEngine::prepare: connection references unknown node");

            const auto targetIdx = targetIt->second;
            if (targetIdx >= nodeCount)
                throw std::runtime_error("GraphEngine::prepare: connection index out of range");

            ++indegree[targetIdx];
        }
    }

    std::queue<size_t> ready;
    for (size_t i = 0; i < nodeCount; ++i)
    {
        if (indegree[i] == 0)
            ready.push(i);
    }

    std::vector<size_t> order;
    order.reserve(nodeCount);

    while (! ready.empty())
    {
        const auto idx = ready.front();
        ready.pop();
        order.push_back(idx);

        for (const auto& targetId : nodes_[idx].outputs)
        {
            const auto targetKey = toKey(targetId);
            const auto targetIt = indexById_.find(targetKey);
            if (targetIt == indexById_.end())
                continue;

            const auto targetIdx = targetIt->second;
            if (indegree[targetIdx] <= 0)
                continue;

            --indegree[targetIdx];
            if (indegree[targetIdx] == 0)
                ready.push(targetIdx);
        }
    }

    if (order.size() != nodeCount)
        throw std::runtime_error("GraphEngine::prepare: graph contains a cycle");

    schedule_.reserve(nodeCount);
    for (const auto idx : order)
        schedule_.push_back(nodes_[idx].id);
}
} // namespace host::graph
