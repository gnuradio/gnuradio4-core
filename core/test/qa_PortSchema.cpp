#include <boost/ut.hpp>

#include <array>
#include <complex>
#include <cstdint>
#include <memory>
#include <tuple>
#include <vector>

#include <gnuradio-4.0/BlockMerging.hpp>
#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

namespace qa_port_schema {
using gr::property_map;
using gr::pmt::Value;

struct SchemaBlock : gr::Block<SchemaBlock> {
    std::vector<gr::PortIn<std::complex<float>, gr::Async, gr::Optional>> samples;
    std::vector<gr::PortOut<std::uint32_t>>                               indices;
    std::array<gr::PortIn<float>, 1>                                      reference;
    std::array<gr::PortIn<float>, 3>                                      channels;
    std::array<gr::PortOut<float>, 0>                                     zero;
    std::tuple<gr::PortOut<float>, gr::PortOut<double>>                   tuple;
    gr::MsgPortIn                                                         messages;

    struct Settings {
        gr::Annotated<gr::Size_t, gr::PortCountFor<"samples">, gr::RuntimeDefault> count = 0U;
        GR_MAKE_REFLECTABLE(Settings, count);
    } settings;
    GR_MAKE_REFLECTABLE(SchemaBlock, samples, indices, reference, channels, zero, tuple, messages, settings);

    gr::work::Status processBulk(auto&&...) { return gr::work::Status::OK; }
};

struct NoPorts : gr::Block<NoPorts> {
    GR_MAKE_REFLECTABLE(NoPorts);
};

struct Renamed : gr::Block<Renamed> {
    gr::PortIn<float>     first;
    gr::PortOut<double>   second;
    static constexpr auto offset = gr::refl::data_member_count<gr::Block<Renamed>>;
    using OverridePortList       = gr::meta::typelist<gr::PortIn<float>::make_port_descriptor<"shared", gr::detail::SinglePort, 0, offset>, gr::PortOut<double>::make_port_descriptor<"shared", gr::detail::SinglePort, 0, offset + 1>>;
    GR_MAKE_REFLECTABLE(Renamed, first, second);

    [[nodiscard]] double processOne(float x) const noexcept { return static_cast<double>(x); }
};

struct Pass : gr::Block<Pass> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;
    GR_MAKE_REFLECTABLE(Pass, in, out);

    [[nodiscard]] float processOne(float x) const noexcept { return x; }
};

struct Add : gr::Block<Add> {
    gr::PortIn<float>  in;
    gr::PortIn<float>  other;
    gr::PortOut<float> sum;
    GR_MAKE_REFLECTABLE(Add, in, other, sum);

    [[nodiscard]] float processOne(float x, float y) const noexcept { return x + y; }
};

const property_map& mapAt(const property_map& map, const char* key) {
    const auto* nested = map.at(key).get_if<property_map>();
    boost::ut::expect(boost::ut::fatal(nested != nullptr)) << key;
    return *nested;
}

const boost::ut::suite<"port schema"> schemaTests = [] {
    using namespace boost::ut;

    "empty vectors retain their own element types and port attributes"_test = [] {
        gr::BlockWrapper<SchemaBlock> block;
        const auto&                   schema = mapAt(block.typeDeclarations(), "gr:port_schema");
        expect(schema.at("version") == Value(std::uint32_t{1}));
        const auto& inputs  = mapAt(schema, "inputs");
        const auto& samples = mapAt(inputs, "samples");
        expect(samples.at("type") == Value("complex<float32>"));
        expect(samples.at("collection_kind") == Value("dynamic"));
        expect(!samples.contains("fixed_extent"));
        expect(samples.at("port_kind") == Value("stream"));
        expect(samples.at("is_optional") == Value(true));
        expect(samples.at("is_synchronous") == Value(false));
        const auto& messages = mapAt(inputs, "messages");
        expect(messages.at("port_kind") == Value("message"));
        expect(messages.at("is_synchronous") == Value(true));
        // Only reference and channels contribute to the stream cache, even with a synchronous message port.
        expect(block.blockRef().inputStreamCache.types().size() == 4UZ);
        const auto& indices = mapAt(mapAt(schema, "outputs"), "indices");
        expect(indices.at("type") == Value("uint32"));
        expect(indices.at("is_optional") == Value(false));
        expect(indices.at("is_synchronous") == Value(true));
        expect(block.blockRef().samples.empty() && block.blockRef().indices.empty());

        // The first dynamic lookup must still see an element added after the schema was read.
        block.blockRef().indices.resize(1);
        expect(block.dynamicOutputPort("indices#0").has_value());
        expect(!block.dynamicOutputPort("indices#0suffix").has_value());
        expect(!indices.contains("fixed_extent"));
    };

    "fixed arrays retain zero, one and larger extents while tuple members remain singles"_test = [] {
        gr::BlockWrapper<SchemaBlock> block;
        const auto&                   schema    = mapAt(block.typeDeclarations(), "gr:port_schema");
        const auto&                   inputs    = mapAt(schema, "inputs");
        const auto&                   outputs   = mapAt(schema, "outputs");
        const auto&                   reference = mapAt(inputs, "reference");
        expect(reference.at("collection_kind") == Value("fixed"));
        expect(reference.at("type") == Value("float32"));
        expect(reference.at("fixed_extent") == Value(std::uint64_t{1}));
        expect(mapAt(inputs, "channels").at("fixed_extent") == Value(std::uint64_t{3}));
        expect(mapAt(outputs, "zero").at("fixed_extent") == Value(std::uint64_t{0}));
        expect(mapAt(outputs, "tuple0").at("collection_kind") == Value("single"));
        expect(!mapAt(outputs, "tuple0").contains("fixed_extent"));
        expect(mapAt(outputs, "tuple1").at("type") == Value("float64"));
        expect(block.dynamicInputPort("reference#0").has_value());
        expect(block.dynamicOutputPort("tuple1").has_value());
    };

    "an override may expose the same name in opposite directions"_test = [] {
        gr::BlockWrapper<Renamed> block;
        const auto&               schema = mapAt(block.typeDeclarations(), "gr:port_schema");
        expect(mapAt(mapAt(schema, "inputs"), "shared").at("type") == Value("float32"));
        expect(mapAt(mapAt(schema, "outputs"), "shared").at("type") == Value("float64"));
        const auto input  = block.dynamicInputPort("shared");
        const auto output = block.dynamicOutputPort("shared");
        expect(fatal(input.has_value() && output.has_value()));
        expect((*input)->typeName() == "float32");
        expect((*output)->typeName() == "float64");
    };

    "merged blocks expose only external ports and omit ambiguous schemas"_test = [] {
        const auto& meta    = gr::Merge<Pass, "out", Add, "in">::typeDeclarations();
        const auto& schema  = mapAt(meta, "gr:port_schema");
        const auto& inputs  = mapAt(schema, "inputs");
        const auto& outputs = mapAt(schema, "outputs");
        expect(meta.at("stride::default") == Value(gr::Size_t{0}));
        expect(mapAt(inputs, "in").at("index") == Value(std::uint64_t{0}));
        expect(mapAt(inputs, "other").at("index") == Value(std::uint64_t{1}));
        expect(inputs.size() == 2UZ && inputs.contains("in") && inputs.contains("other"));
        expect(outputs.size() == 1UZ && outputs.contains("sum"));
        // Joining the other input leaves two external inputs named "in".
        const auto& ambiguous = gr::Merge<Pass, "out", Add, "other">::typeDeclarations();
        expect(!ambiguous.contains("gr:port_schema"));
    };

    "an empty declaration is distinct from externally managed ports"_test = [] {
        const auto  meta   = NoPorts::typeDeclarations();
        const auto& schema = mapAt(meta, "gr:port_schema");
        expect(mapAt(schema, "inputs").empty() && mapAt(schema, "outputs").empty());
        expect(!gr::Graph::typeDeclarations().contains("gr:port_schema"));
        expect(!gr::scheduler::Simple<>::typeDeclarations().contains("gr:port_schema"));
    };

    "block serialization carries the schema through type_declarations without requesting ports"_test = [] {
        gr::BlockRegistry     registry;
        gr::SchedulerRegistry schedulers;
        gr::PluginLoader      loader(registry, schedulers, {});
        expect(registry.insert<SchemaBlock>("=schema"));
        const auto type = loader.describeBlock("schema");
        expect(fatal(type.has_value()));
        const auto& inputs = mapAt(mapAt(*type->declarations, "gr:port_schema"), "inputs");
        expect(mapAt(inputs, "samples").at("collection_kind") == Value("dynamic"));
        expect(type->declarations->at("count::port_count_for") == Value("samples"));
        expect(type->declarations->at("count::runtime_default") == Value(true));
        expect(!type->declarations->contains("count::default"));
        const auto block = std::make_shared<gr::BlockWrapper<SchemaBlock>>();
        expect(type->declarations.get() == &block->typeDeclarations());
        const gr::BlockWrapper<SchemaBlock> other;
        static_assert(std::same_as<decltype(block->typeDeclarations()), const gr::property_map&>);
        expect(&other.typeDeclarations() == &block->typeDeclarations());
        const auto saved = gr::serializeBlock(loader, block, gr::BlockSerializationFlags::StaticData);
        expect(mapAt(saved, "type_declarations").at("gr:port_schema") == block->typeDeclarations().at("gr:port_schema"));
        expect(!saved.contains("input_ports") && !saved.contains("output_ports"));
    };
};
} // namespace qa_port_schema
