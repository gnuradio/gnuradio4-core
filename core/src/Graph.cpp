#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Graph_yaml_importer.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gnuradio-4.0/RecipeInstantiation.hpp>

#include <charconv>
#include <iterator>

namespace gr {

Graph::Graph(property_map settings) : gr::Block<Graph>(std::move(settings)), _pluginLoader(std::addressof(gr::globalPluginLoader())) {
    _blocks.reserve(100); // TODO: remove

    propertyCallbacks[graph::property::kInspectBlock]           = static_cast<BlockBase::PropertyCallback>(&Graph::propertyCallbackInspectBlock);
    propertyCallbacks[graph::property::kGraphInspect]           = static_cast<BlockBase::PropertyCallback>(&Graph::propertyCallbackGraphInspect);
    propertyCallbacks[graph::property::kRegistryBlockTypes]     = static_cast<BlockBase::PropertyCallback>(&Graph::propertyCallbackRegistryBlockTypes);
    propertyCallbacks[graph::property::kRegistrySchedulerTypes] = static_cast<BlockBase::PropertyCallback>(&Graph::propertyCallbackRegistrySchedulerTypes);
}

std::expected<std::shared_ptr<BlockModel>, Error> Graph::emplaceBlock(std::string_view type, property_map initialSettings) try {
    if (type.starts_with("gr::Graph")) {
        // the nested graph inherits this graph's plugin loader, so blocks resolvable here stay
        // resolvable inside the subgraph
        auto subGraphModel = std::unique_ptr<BlockModel>(std::make_unique<GraphWrapper<Graph>>(Graph(*_pluginLoader, std::move(initialSettings))).release());
        return addBlock(std::move(subGraphModel));
    }

    // A block built from a YAML definition takes only the parameters the definition exports, since its interior is
    // derived from them, and refuses any other key by name, the caller's `name` included. The exported parameters
    // travel with the instantiation; the label goes through setName(), as the reader applies a file's label, and the
    // remaining keys load as settings before the block joins the graph. A refused setting is an error, and the graph
    // keeps the blocks it held. A registered or plugin-provided type declares nothing and takes its whole map.
    detail::RecipeParameterSplit split = detail::splitRecipeParameters(*_pluginLoader, type, std::move(initialSettings));
    if (split.fromDefinition) {
        std::expected<std::shared_ptr<BlockModel>, Error> composite = detail::instantiateRecipe(*_pluginLoader, type, detail::remainingName(split), split);
        if (!composite.has_value()) {
            return std::unexpected(std::move(composite.error()));
        }
        if (*composite) {
            return addBlock(std::move(*composite));
        }
    }

    initialSettings = std::move(split.remaining);
    if (std::shared_ptr<BlockModel> block_load = _pluginLoader->instantiate(type, initialSettings); block_load) {
        return addBlock(std::move(block_load));
    } else if (std::shared_ptr<SchedulerModel> scheduler_load = _pluginLoader->instantiateScheduler(type, initialSettings); scheduler_load) {
        return addBlock(SchedulerModel::asBlockModelPtr(scheduler_load));
    }
    return std::unexpected(Error(std::format("Cannot create block '{}'", type)));
} catch (const settings::RefusedSettings& refused) { // a constructor, init() or a recipe refuses a setting
    return std::unexpected(Error(refused));
}

std::expected<std::pair<std::shared_ptr<BlockModel>, std::shared_ptr<BlockModel>>, Error> Graph::replaceBlock(std::string_view uniqueName, std::string_view type, const property_map& properties) try {
    auto found = std::ranges::find_if(_blocks, [&uniqueName](const auto& block) { return block->uniqueName() == uniqueName; });
    if (found == _blocks.end()) {
        return std::unexpected(Error(std::format("Block {} was not found in {}", uniqueName, this->unique_name)));
    }
    if (std::ranges::any_of(_exportedPorts, [&uniqueName](const ExportedPort& exported) { return exported.blockName == uniqueName; })) {
        return std::unexpected(Error(std::format("Block {} in {} exports a port and cannot be replaced", uniqueName, this->unique_name)));
    }
    const std::shared_ptr<BlockModel> replaced = *found;

    // the replacement is built as emplaceBlock() builds a new block
    std::shared_ptr<BlockModel>  newBlock;
    detail::RecipeParameterSplit split = detail::splitRecipeParameters(*_pluginLoader, type, properties);
    if (split.fromDefinition) {
        std::expected<std::shared_ptr<BlockModel>, Error> composite = detail::instantiateRecipe(*_pluginLoader, type, detail::remainingName(split), split);
        if (!composite.has_value()) {
            return std::unexpected(std::move(composite.error()));
        }
        newBlock = std::move(*composite);
    }
    if (!newBlock) {
        newBlock = _pluginLoader->instantiate(type, split.remaining);
    }
    if (!newBlock) {
        return std::unexpected(Error(std::format("Can not create block {}", type)));
    }
    newBlock->mergeMetaInformation(replaced->metaInformation());
    newBlock->init(_progress, this->compute_domain); // a setting can size a port collection

    // Each port of the replaced block that an edge names pairs with one port of the new block. All pairs are checked
    // before any buffer moves.
    struct PortPair {
        DynamicPort* replacedPort;
        DynamicPort* newPort;
    };
    std::vector<PortPair> pairs;
    auto                  pairPort = [&](const PortDefinition& definition, bool isOutput) -> std::expected<void, Error> {
        auto replacedPort = isOutput ? replaced->dynamicOutputPort(definition) : replaced->dynamicInputPort(definition);
        auto newPort      = isOutput ? newBlock->dynamicOutputPort(definition) : newBlock->dynamicInputPort(definition);
        if (!replacedPort || !newPort) {
            return std::unexpected(Error(std::format("Block {} cannot replace {} in {}: {}", type, uniqueName, this->unique_name, (!newPort ? newPort.error() : replacedPort.error()).message)));
        }
        if (auto exchange = (*replacedPort)->checkHandlerExchange(**newPort); !exchange) {
            return std::unexpected(Error(std::format("Block {} cannot replace {} in {}: {}", type, uniqueName, this->unique_name, exchange.error().message)));
        }
        if ((*replacedPort)->domain() != (*newPort)->domain()) {
            return std::unexpected(Error(std::format("Block {} cannot replace {} in {}: port {} is in domain {}, not {}", type, uniqueName, this->unique_name, (*newPort)->metaInfo.name, (*newPort)->domain(), (*replacedPort)->domain())));
        }
        for (const PortPair& pair : pairs) {
            if ((pair.replacedPort == *replacedPort) != (pair.newPort == *newPort)) {
                return std::unexpected(Error(std::format("Block {} cannot replace {} in {}: two edges name one port on one block and two ports on the other", type, uniqueName, this->unique_name)));
            }
        }
        if (std::ranges::none_of(pairs, [&replacedPort](const PortPair& pair) { return pair.replacedPort == *replacedPort; })) {
            pairs.push_back({*replacedPort, *newPort});
        }
        return {};
    };

    for (const Edge& edge : _edges) {
        if (edge._sourceBlock == replaced) {
            if (auto paired = pairPort(edge._sourcePortDefinition, true); !paired) {
                return std::unexpected(std::move(paired.error()));
            }
        }
        if (edge._destinationBlock == replaced) {
            if (auto paired = pairPort(edge._destinationPortDefinition, false); !paired) {
                return std::unexpected(std::move(paired.error()));
            }
        }
    }

    for (const PortPair& pair : pairs) {
        pair.replacedPort->exchangeHandlers(*pair.newPort);
    }
    for (Edge& edge : _edges) {
        if (edge._sourceBlock == replaced) {
            edge._sourceBlock = newBlock;
        }
        if (edge._destinationBlock == replaced) {
            edge._destinationBlock = newBlock;
        }
    }
    unlinkSettings(*replaced);
    *found = newBlock;
    linkSettings(*newBlock);
    sizeUnconnectedOptionalOutputs(*newBlock);

    return std::make_pair(replaced, newBlock);
} catch (const settings::RefusedSettings& refused) { // a constructor, init() or a recipe refuses a setting
    return std::unexpected(Error(refused));
}

namespace {
// the index a port definition names in `collection` of `ports`, or nothing for a port of another collection
[[nodiscard]] std::optional<std::size_t> indexInCollection(const PortDefinition& definition, BlockModel::DynamicPorts& ports, std::string_view collection) {
    if (const auto* byIndex = std::get_if<PortDefinition::IndexBased>(&definition.definition)) {
        if (byIndex->topLevel >= ports.size()) {
            return std::nullopt;
        }
        const auto* named = std::get_if<BlockModel::NamedPortCollection>(&ports[byIndex->topLevel]);
        return named != nullptr && named->name == collection ? std::optional(byIndex->subIndex) : std::nullopt;
    }
    const std::string_view name      = std::get<PortDefinition::StringBased>(definition.definition).name;
    const std::size_t      separator = name.find('#');
    if (separator == std::string_view::npos || name.substr(0UZ, separator) != collection) {
        return std::nullopt;
    }
    std::size_t            index  = 0UZ;
    const std::string_view digits = name.substr(separator + 1UZ);
    if (std::from_chars(digits.data(), digits.data() + digits.size(), index).ec != std::errc()) {
        return std::nullopt;
    }
    return index;
}
} // namespace

std::optional<std::string> Graph::SettingsLink::edgeAtOrPast(std::string_view collection, std::size_t count) const {
    // the wrapper's export refers to the port inside the collection, which a resize either way may move or destroy
    const std::string member = std::format("{}#", collection);
    for (const ExportedPort& exported : graph->_exportedPorts) {
        if (exported.blockName == block->uniqueName() && exported.portName.starts_with(member)) {
            return std::format("{}, exported", exported.portName);
        }
    }
    for (const Edge& edge : graph->_edges) {
        if (edge._sourceBlock.get() == block) {
            if (const std::optional<std::size_t> index = indexInCollection(edge._sourcePortDefinition, block->dynamicOutputPorts(), collection); index && *index >= count) {
                return std::format("{}#{}", collection, *index);
            }
        }
        if (edge._destinationBlock.get() == block) {
            if (const std::optional<std::size_t> index = indexInCollection(edge._destinationPortDefinition, block->dynamicInputPorts(), collection); index && *index >= count) {
                return std::format("{}#{}", collection, *index);
            }
        }
    }
    return std::nullopt;
}

void Graph::SettingsLink::refreshPorts() {
    block->reloadDynamicPorts();
    // the edges bind their ports again at the next start
    for (Edge& edge : graph->_edges) {
        if (edge._sourceBlock.get() == block || edge._destinationBlock.get() == block) {
            edge._state = Edge::EdgeState::WaitingToBeConnected;
        }
    }
}

void Graph::linkSettings(BlockModel& block) {
    if (block.blockCategory() == block::Category::ScheduledBlockGroup) { // a stopped scheduler applies its settings at the call, and a running one at its next start
        return;
    }
    const std::unique_ptr<SettingsLink>& link = _settingsLinks.emplace_back(std::make_unique<SettingsLink>(*this, block));
    settings::detail::settingsOf(block).attachGraph(link.get());
}

void Graph::leaveScheduler(BlockModel& block) {
    if (settings::detail::SchedulerLink* link = settings::detail::settingsOf(block).schedulerLink(); link != nullptr) {
        settings::detail::settingsOf(block).detachScheduler(link);
    }
    if (block.blockCategory() == block::Category::TransparentBlockGroup) {
        std::ranges::for_each(block.blocks(), [](const std::shared_ptr<BlockModel>& inner) { leaveScheduler(*inner); });
    }
}

void Graph::unlinkSettings(BlockModel& block) {
    // a block kept past its scheduler would call a destroyed link. The scheduler that removes a block still running
    // detaches it once its stop has run, and the stop's notifications reach that scheduler's readers
    if (!lifecycle::isActive(block.state()) && block.state() != lifecycle::State::REQUESTED_STOP) {
        leaveScheduler(block);
    }
    std::erase_if(_settingsLinks, [&block](const std::unique_ptr<SettingsLink>& link) {
        if (link->block != &block) {
            return false;
        }
        settings::detail::settingsOf(*link->block).detachGraph(link.get());
        return true;
    });
}

void Graph::unlinkAllSettings() {
    for (const std::unique_ptr<SettingsLink>& link : _settingsLinks) {
        settings::detail::settingsOf(*link->block).detachGraph(link.get());
        leaveScheduler(*link->block);
    }
    _settingsLinks.clear();
}

std::vector<std::string> Graph::blocksAddedWithoutInit() const {
    std::vector<std::string> names;
    for (const std::shared_ptr<BlockModel>& block : _blocks) {
        if (block->blockCategory() == block::Category::TransparentBlockGroup && block->graph() != nullptr) {
            std::ranges::move(block->graph()->blocksAddedWithoutInit(), std::back_inserter(names));
        }
        if (block->blockCategory() != block::Category::ScheduledBlockGroup && std::ranges::none_of(_settingsLinks, [&block](const std::unique_ptr<SettingsLink>& link) { return link->block == block.get(); })) {
            names.emplace_back(block->uniqueName());
        }
    }
    return names;
}

std::optional<Message> Graph::propertyCallbackRegistryBlockTypes([[maybe_unused]] std::string_view propertyName, Message message) {
    assert(propertyName == graph::property::kRegistryBlockTypes);
    const auto&        availableBlocks = _pluginLoader->availableBlocks();
    Tensor<pmt::Value> types(availableBlocks | std::views::transform([](const std::string& type) { return pmt::Value(type); }));
    message.data = property_map{{"types", types}};
    return message;
}

std::optional<Message> Graph::propertyCallbackRegistrySchedulerTypes([[maybe_unused]] std::string_view propertyName, Message message) {
    assert(propertyName == graph::property::kRegistrySchedulerTypes);
    const auto&        availableSchedulers = _pluginLoader->availableSchedulers();
    Tensor<pmt::Value> types(availableSchedulers | std::views::transform([](const std::string& type) { return pmt::Value(type); }));
    message.data = property_map{{"types", types}};
    return message;
}

std::optional<Message> Graph::propertyCallbackInspectBlock([[maybe_unused]] std::string_view propertyName, Message message) {
    assert(propertyName == graph::property::kInspectBlock);
    using namespace std::string_literals;

    gr::Message reply;
    reply.endpoint = graph::property::kBlockInspected;

    if (!message.data) {
        reply.data = std::unexpected(Error{"Invalid block specification"s});
        return reply;
    }
    const auto& data       = *message.data;
    const auto  uniqueName = data.at("uniqueName").value_or(std::string_view{});
    if (uniqueName.empty()) {
        reply.data = std::unexpected(Error{"Invalid block specification"s});
        return reply;
    }

    auto it = std::ranges::find_if(_blocks, [&uniqueName](const auto& block) { return block->uniqueName() == uniqueName; });
    if (it == _blocks.end()) {
        reply.data = std::unexpected(Error{std::format("Block {} was not found in {}", uniqueName, this->unique_name)});
        return reply;
    }

    const bool yamlSerialize = [&] {
        if (const auto fmt = data.find("serialization_format"); fmt != data.cend()) {
            return fmt->second == "yaml";
        }
        return false;
    }();

    if (yamlSerialize) {
        reply.data = property_map{{"yamlData", pmt::yaml::serialize(serializeBlock(*_pluginLoader, *it, BlockSerializationFlags::All))}};
    } else {
        reply.data = serializeBlock(*_pluginLoader, *it, BlockSerializationFlags::All);
    }
    return {reply};
}

std::optional<Message> Graph::propertyCallbackGraphInspect([[maybe_unused]] std::string_view propertyName, Message message) {
    assert(propertyName == graph::property::kGraphInspect);

    if (const bool yamlSerialize =
            [&] {
                if (!message.data) {
                    return false;
                }
                if (const auto it = message.data->find("serialization_format"); it != message.data->cend()) {
                    return it->second == "yaml";
                }
                return false;
            }();
        !yamlSerialize) {
        message.data = [&] {
            property_map _result;
            auto&        result = _result;

            result[std::pmr::string(serialization_fields::BLOCK_NAME)]        = std::string(name);
            result[std::pmr::string(serialization_fields::BLOCK_UNIQUE_NAME)] = std::string(unique_name);
            result[std::pmr::string(serialization_fields::BLOCK_CATEGORY)]    = std::string(gr::meta::enumName(blockCategory).value_or(""));

            property_map serializedChildren;
            for (const auto& child : blocks()) {
                serializedChildren[std::pmr::string(child->uniqueName())] = serializeBlock(*_pluginLoader, child, BlockSerializationFlags::All);
            }
            result[std::pmr::string(serialization_fields::BLOCK_CHILDREN)] = std::move(serializedChildren);

            property_map serializedEdges;
            std::size_t  index = 0UZ;
            for (const auto& edge : edges()) {
                serializedEdges[convert_string_domain(std::to_string(index))] = serializeEdge(edge);
                index++;
            }
            result[std::pmr::string(serialization_fields::BLOCK_EDGES)] = std::move(serializedEdges);
            return result;
        }();
    } else {
        message.data = {{"yamlData", saveGrc(*_pluginLoader, *this)}};
    }

    message.endpoint = graph::property::kGraphInspected;
    return message;
}
} // namespace gr
