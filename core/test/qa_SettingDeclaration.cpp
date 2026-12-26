#include <boost/ut.hpp>

#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/SettingDeclaration.hpp>

namespace qa_setting_declaration {

using gr::property_map;
using gr::pmt::Value;
using gr::settings::detail::Declaration;
using gr::settings::detail::DeclarationTable;

enum class Mode { automatic, manual };
enum class Taper { rectangular, hann, hamming };

// one setting per kind of predicate in Limits, for the metadata a tool reads
struct Bounded : gr::Block<Bounded> {
    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        gr::Annotated<float, gr::Limits<gr::Over<0.f>, gr::Max<0.5f>>>           cutoff     = 0.25f;
        gr::Annotated<gr::Size_t, gr::Limits<gr::OneOf<1U, 2U, 4U>>>             decimation = 2U;
        gr::Annotated<gr::Size_t, gr::Limits<gr::Min<1U>>>                       taps       = 8U;
        gr::Annotated<Taper, gr::Limits<gr::OneOf<Taper::hann, Taper::hamming>>> taper      = Taper::hann;

        GR_MAKE_REFLECTABLE(Settings, cutoff, decimation, taps, taper);
    } settings;

    GR_MAKE_REFLECTABLE(Bounded, in, out, settings);

    [[nodiscard]] constexpr float processOne(float x) const noexcept { return x; }
};

struct Device : gr::Block<Device> {
    inline static int probes = 0;
    struct Settings {
        static constexpr bool kReflectDefaults = false;
        int                   gain             = ++probes;
        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;
    GR_MAKE_REFLECTABLE(Device, settings);
};

struct DefaultBase {
    int gain = 7;
    GR_MAKE_REFLECTABLE(DefaultBase, gain);
};

struct Inherited : gr::Block<Inherited> {
    struct Settings : Device::Settings {
        int reading = ++Device::probes;
        GR_MAKE_REFLECTABLE(Settings, reading);
    } settings;
    GR_MAKE_REFLECTABLE(Inherited, settings);
};

struct Runtime : gr::Block<Runtime> {
    inline static int initializations = 0;
    struct Settings {
        Settings() { ++initializations; }
        gr::Annotated<std::string, gr::RuntimeDefault, gr::Doc<"device serial">> serial{};
        int                                                                      gain = 42;
        GR_MAKE_REFLECTABLE(Settings, serial, gain);
    } settings;
    GR_MAKE_REFLECTABLE(Runtime, settings);
};

struct Throws : gr::Block<Throws> {
    struct Settings {
        Settings() { throw std::runtime_error("no default"); }
        int                                      gain = 8;
        gr::Annotated<float, gr::RuntimeDefault> rate = 0.f;
        GR_MAKE_REFLECTABLE(Settings, gain, rate);
    } settings;
    GR_MAKE_REFLECTABLE(Throws, settings);
};

struct Independent : gr::Block<Independent> {
    struct Settings : DefaultBase {
        const std::int64_t       offset  = -42;
        std::uint64_t            count   = UINT64_MAX;
        bool                     enabled = false;
        std::string              text{};
        std::complex<double>     value{1., -2.};
        std::vector<float>       empty{};
        property_map             data{{"key", 3}};
        std::vector<std::string> labels{"first", "second"};
        gr::Tensor<float>        weights{1.f, 2.f};
        Value                    extra{3};
        gr::meta::immutable<int> scaled = gain * 2;
        GR_MAKE_REFLECTABLE(Settings, offset, count, enabled, text, value, empty, data, labels, weights, extra, scaled);
    } settings;
    GR_MAKE_REFLECTABLE(Independent, settings);
};

struct Mixer : gr::Block<Mixer> {
    using Description                   = gr::Doc<"a reflected block that declares its keys by annotations">;
    inline static int  constructions    = 0;
    inline static bool failConstruction = false;
    explicit Mixer(gr::property_map params = {}) : Block(std::move(params)) {
        ++constructions;
        if (failConstruction) {
            throw std::runtime_error("constructor unavailable");
        }
    }

    gr::PortIn<float>  in;
    gr::PortOut<float> out;

    struct Settings {
        gr::Annotated<float, gr::Unit<"S/s">, gr::Doc<"the input's rate">, gr::Limits<gr::Min<1.f>, gr::Max<1e7f>>> sample_rate = 1e6f;
        double                                                                                                      ppm         = 0.0;
        Mode                                                                                                        mode        = Mode::automatic;
        std::vector<float>                                                                                          taps        = {1.f};
        std::array<double, 2UZ>                                                                                     corner      = {0.0, 1.0};

        GR_MAKE_REFLECTABLE(Settings, sample_rate, ppm, mode, taps, corner);
    } settings;

    GR_MAKE_REFLECTABLE(Mixer, in, out, settings);

    [[nodiscard]] constexpr float processOne(float x) const noexcept { return x; }
};

// one key for each update policy, port declaration and access the annotations and the struct Status export
struct Exported : gr::Block<Exported> {
    using Description = gr::Doc<"a reflected block with one key per exported annotation">;

    std::vector<gr::PortIn<float>>  inputs{1UZ};
    std::vector<gr::PortOut<float>> outputs{1UZ};
    std::vector<gr::PortOut<float>> extras{1UZ};

    struct Settings {
        gr::Annotated<float, gr::StoppedOnly>                                                                               stopped_key  = 0.f;
        gr::Annotated<gr::Size_t, gr::PortCountFor<"inputs">, gr::Limits<gr::Min<gr::Size_t{1U}>, gr::Max<gr::Size_t{8U}>>> n_inputs     = 1U;
        gr::Annotated<gr::Size_t, gr::PortCountFor<"outputs", "extras">, gr::StoppedOnly>                                   n_outputs    = 1U;
        float                                                                                                               plain_key    = 0.f;
        std::size_t                                                                                                         sample_count = 0UZ;

        GR_MAKE_REFLECTABLE(Settings, stopped_key, n_inputs, n_outputs, plain_key, sample_count);
    } settings;

    struct Status {
        gr::Annotated<double> level = 0.0;

        GR_MAKE_REFLECTABLE(Status, level);
    } status;

    GR_MAKE_REFLECTABLE(Exported, inputs, outputs, extras, settings, status);

    gr::work::Status processBulk(auto&, auto&, auto&) { return gr::work::Status::OK; }
};

// a tuner that holds its settings in its struct `settings` and reports a gain in its struct `status`
template<typename T>
struct StructTuner : gr::Block<StructTuner<T>> {
    using Description = gr::Doc<"a tuner over a set of inputs">;

    std::vector<gr::PortIn<T>> inputs{1UZ};
    gr::PortOut<T>             out;

    struct Settings {
        gr::Annotated<float, gr::Unit<"S/s">, gr::Doc<"the input's rate">, gr::Limits<gr::Min<1.f>, gr::Max<1e7f>>> sample_rate = 1e6f;
        gr::Annotated<gr::Size_t, gr::PortCountFor<"inputs">, gr::StoppedOnly>                                      n_inputs    = 1U;
        Mode                                                                                                        mode        = Mode::automatic;
        std::vector<T>                                                                                              taps        = {T{1}};
        gr::Annotated<std::pmr::string>                                                                             label       = std::pmr::string("tuner");
        gr::Annotated<float>                                                                                        level       = 0.f;

        GR_MAKE_REFLECTABLE(Settings, sample_rate, n_inputs, mode, taps, label, level);
    } settings;

    struct Status {
        gr::Annotated<float> agc_gain = 0.f;

        GR_MAKE_REFLECTABLE(Status, agc_gain);
    } status;

    GR_MAKE_REFLECTABLE(StructTuner, inputs, out, settings, status);

    gr::work::Status processBulk(auto&, auto&) { return gr::work::Status::OK; }
};

[[nodiscard]] const Declaration& declarationOf(const DeclarationTable& table, std::string_view key) {
    const Declaration* found = table.find(key);
    if (found == nullptr) {
        throw std::runtime_error(std::format("no declaration of '{}'", key));
    }
    return *found;
}

[[nodiscard]] std::string metaText(const property_map& meta, std::string_view key) {
    const auto it = meta.find(key);
    return it != meta.end() ? std::string(it->second.value_or(std::string_view{})) : std::string("<none>");
}

} // namespace qa_setting_declaration

const boost::ut::suite<"convert"> _convert = [] {
    using namespace boost::ut;
    using namespace qa_setting_declaration;
    using gr::settings::detail::convert;
    using gr::settings::detail::declarationTable;
    using gr::settings::detail::refuseByLimits;

    // the value a key of the metadata's type `type` takes for `sent`, or the reason it refuses it
    static constexpr auto convertAs = [](std::string_view type, const Value& sent) { return convert(Declaration{.name = "key", .type = gr::settings::detail::parseTypeName(type).value()}, sent); };
    static constexpr auto refusal   = [](std::string_view type, const Value& sent) {
        const std::expected<Value, std::string> converted = convertAs(type, sent);
        return converted ? std::string{} : converted.error();
    };
    using Converted = std::expected<Value, std::string>;

    "a number sent to a floating-point key takes the nearest value the key holds"_test = [] {
        expect(convertAs("float64", Value(std::int32_t{7})) == Converted(Value(7.0)));
        expect(convertAs("float32", Value(std::int64_t{16'777'217})) == Converted(Value(16'777'216.0f))) << "2^24 + 1 rounds as a double does";
        expect(convertAs("float64", Value((std::int64_t{1} << 53) + 1)) == Converted(Value(0x1p53))) << "2^53 + 1";
        expect(convertAs("float32", Value(std::numeric_limits<std::uint64_t>::max())) == Converted(Value(0x1p64f)));
        expect(convertAs("float32", Value(0.1)) == Converted(Value(0.1f)));
        expect(!convertAs("float32", Value(1e300)).has_value()) << "past the float range";
        const Converted notANumber = convertAs("float32", Value(std::numeric_limits<double>::quiet_NaN()));
        expect(notANumber.has_value() && std::isnan(notANumber->value_or(0.0f))) << "a NaN passes";
        expect(convertAs("float32", Value(-std::numeric_limits<double>::infinity())) == Converted(Value(-std::numeric_limits<float>::infinity())));
        expect(refusal("float32", Value(std::complex<double>{1.0, 2.0})).starts_with("not of type float32")) << "a complex value for a real key";
    };

    "a complex value converts to the other width part by part, and a real number takes a zero imaginary part"_test = [] {
        expect(convertAs("complex32", Value(std::complex<double>{0.5, -1.0})) == Converted(Value(std::complex<float>{0.5f, -1.0f})));
        expect(convertAs("complex32", Value(std::complex<double>{0.1, 0.2})) == Converted(Value(std::complex<float>{0.1f, 0.2f})));
        expect(convertAs("complex64", Value(std::complex<float>{1.5f, 2.0f})) == Converted(Value(std::complex<double>{1.5, 2.0})));
        expect(convertAs("complex32", Value(1.5)) == Converted(Value(std::complex<float>{1.5f, 0.0f})));
        expect(convertAs("complex32", Value(std::int32_t{-2})) == Converted(Value(std::complex<float>{-2.0f, 0.0f})));
        const Converted notANumber = convertAs("complex32", Value(std::numeric_limits<double>::quiet_NaN()));
        expect(notANumber.has_value() && std::isnan(notANumber->value_or(std::complex<float>{}).real())) << "a NaN passes";
        expect(!convertAs("complex32", Value(std::complex<double>{1e300, 0.0})).has_value()) << "a part past the float range";
        expect(eq(refusal("complex32", Value(true)), std::string("not of type complex32: true")));
        expect(eq(refusal("complex32", Value("1.5")), std::string("not of type complex32: 1.5")));
    };

    "a number sent to an integer key must fit exactly, a bool key takes 0 and 1, and a number key refuses a bool"_test = [] {
        expect(convertAs("uint32", Value(7.0)) == Converted(Value(std::uint32_t{7})));
        expect(!convertAs("uint32", Value(7.5)).has_value());
        expect(!convertAs("uint32", Value(std::int32_t{-1})).has_value());
        expect(!convertAs("uint8", Value(std::int64_t{300})).has_value());
        expect(!convertAs("int64", Value(0x1p63)).has_value());
        expect(convertAs("uint32", Value("5")) == Converted(Value(std::uint32_t{5})));
        for (std::string_view text : {"+5", "1e3", "5.0"}) {
            expect(!convertAs("uint32", Value(text)).has_value()) << text;
        }
        expect(convertAs("bool", Value(std::int32_t{1})) == Converted(Value(true)));
        expect(convertAs("bool", Value(std::int64_t{0})) == Converted(Value(false)));
        expect(!convertAs("bool", Value(std::int32_t{2})).has_value());
        expect(refusal("int32", Value(std::complex<double>{1.0, 0.0})).starts_with("not of type int32"));
        expect(eq(refusal("int32", Value(true)), std::string("not of type int32: true"))) << "a bool for an integer key";
        expect(eq(refusal("float32", Value(false)), std::string("not of type float32: false"))) << "a bool for a floating-point key";
    };

    "a list converts element by element by the same rule"_test = [] {
        const Converted          rounded  = convertAs("float32_vector", Value(std::vector<std::int64_t>{16'777'217, 2}));
        const gr::Tensor<float>* elements = rounded ? rounded->get_if<gr::Tensor<float>>() : nullptr;
        expect(fatal(elements != nullptr));
        expect(eq(elements->size(), 2UZ) && eq((*elements)[0UZ], 16'777'216.0f) && eq((*elements)[1UZ], 2.0f));
        expect(refusal("uint8_vector", Value(std::vector<std::int64_t>{1, 300})).starts_with("element 1: "));
        expect(eq(refusal("float32_vector", Value(std::vector<std::complex<double>>{{1.0, 0.0}})), std::string("not of type float32_vector")));
    };

    "the notification level takes a level's name or the empty text"_test = [] {
        const Declaration& level = declarationOf(declarationTable<gr::scheduler::Simple<>>(), "notification_level");
        const auto         loud  = convert(level, Value("loud"));
        expect(fatal(loud.has_value()));
        expect(refuseByLimits(level, *loud) == std::optional<std::string>("not one of: trace, debug, info, warning, error, critical, off (or empty): loud"));
        expect(!refuseByLimits(level, Value("")).has_value());
        expect(!refuseByLimits(level, Value("info")).has_value());
    };
};

const boost::ut::suite<"describe"> _describe = [] {
    using namespace boost::ut;
    using namespace qa_setting_declaration;

    "a runtime default suppresses only that member and the table initializes once"_test = [] {
        const auto& meta = Runtime::typeDeclarations();
        expect(meta.at("serial::runtime_default") == Value(true));
        expect(!meta.contains("serial::default"));
        expect(meta.at("serial::documentation") == Value("device serial"));
        expect(!meta.contains("gain::runtime_default"));
        expect(meta.at("gain::default") == Value(42));
        expect(&meta == &Runtime::typeDeclarations());
        expect(eq(Runtime::initializations, 1));
    };

    "settings defaults are automatic unless disabled or initialization fails"_test = [] {
        const auto& device = Device::typeDeclarations();
        expect(device.contains("gain::type") && !device.contains("gain::default"));
        const auto& ordinary = Bounded::typeDeclarations();
        expect(ordinary.at("cutoff::default") == Value(0.25f));
        const auto& inherited = Inherited::typeDeclarations();
        expect(inherited.contains("reading::type") && !inherited.contains("reading::default"));
        expect(!inherited.contains("gain::default"));
        expect(eq(Device::probes, 0));
        expect(Exported::typeDeclarations().at("n_inputs::default") == Value(gr::Size_t{1}));
        const auto& failed = Throws::typeDeclarations();
        expect(failed.contains("gain::type") && !failed.contains("gain::default"));
        expect(failed.contains("stride::default"));
        expect(failed.at("rate::runtime_default") == Value(true));
        expect(!Exported::typeDeclarations().contains("level::default"));
        const auto& meta = Independent::typeDeclarations();
        expect(meta.at("gain::default") == Value(7));
        expect(meta.at("scaled::default") == Value(14));
        expect(meta.at("weights::default") == Value(gr::Tensor<float>{1.f, 2.f}));
        expect(meta.at("labels::default") == Value(std::vector<std::string>{"first", "second"}));
        expect(meta.at("extra::default") == Value(3));
        expect(meta.at("offset::default") == Value(std::int64_t{-42}));
        expect(meta.at("offset::access") == Value("read_only"));
        expect(meta.at("count::default") == Value(UINT64_MAX));
        expect(meta.at("enabled::default") == Value(false));
        expect(meta.at("text::default") == Value(""));
        expect(meta.at("value::default") == Value(std::complex<double>{1., -2.}));
        expect(meta.at("empty::default") == Value(std::vector<float>{}));
        expect(meta.at("data::default") == Value(property_map{{"key", 3}}));
    };

    "retained descriptions own the declarations after a definition is dropped"_test = [] {
        using Table = gr::settings::detail::DeclarationTable;
        static std::shared_ptr<const Table> current;
        auto                                definition = std::make_shared<Table>();
        definition->blockType                          = "temporary";
        definition->metadata.emplace("description", "original");
        current = std::move(definition);

        gr::BlockRegistry registry;
        const auto        factory  = [](property_map) -> std::unique_ptr<gr::BlockModel> { return {}; };
        const auto        accessor = []() -> const std::shared_ptr<const Table>& { return current; };
        expect(registry.insert("temporary", "", factory, accessor, GR_PLUGIN_CURRENT_ABI_VERSION));
        auto retained = registry.describe("temporary");
        current.reset();
        expect(!registry.describe("temporary"));
        expect(fatal(retained.has_value()));
        expect(eq(retained->canonicalName, std::string("temporary")));
        expect(retained->declarations->at("description") == Value("original"));
    };

    "registry merge keeps each accessor with the winning registration"_test = [] {
        const auto        record = gr::makeBlockRegistration<Mixer, "=alias">([](property_map params) -> std::unique_ptr<gr::BlockModel> { return std::make_unique<gr::BlockWrapper<Mixer>>(std::move(params)); });
        gr::BlockRegistry manual;
        gr::BlockRegistry incoming;
        expect(manual.insert(record.name, "", record.factory));
        expect(gr::insertBlockFactory(incoming, record));
        manual.merge(incoming);
        gr::BlockRegistry moved(std::move(manual));
        expect(!moved.describe(record.name));
        auto saved = moved.takeEntries();
        expect(moved.insert("alias", "", record.factory));
        expect(!moved.describe("alias"));
        moved.restoreEntries(std::move(saved), false);
        const auto alias = moved.describe("alias");
        expect(fatal(alias.has_value()));
        expect(alias->declarations.get() == &Mixer::typeDeclarations());
    };

    "registry declarations do not require construction"_test = [] {
        gr::BlockRegistry registry;
        Mixer::constructions = 0;
        {
            Mixer::failConstruction   = true;
            gr::on_scope_exit restore = [] { Mixer::failConstruction = false; };
            expect(registry.insert<Mixer>("=documented"));
            const auto type = registry.describe("documented");
            expect(fatal(type.has_value()));
            expect(eq(type->canonicalName, gr::meta::type_name<Mixer>()));
            expect(type->declarations.get() == &Mixer::typeDeclarations());
            expect(eq(metaText(*type->declarations, "sample_rate::documentation"), std::string("the input's rate")));
            expect(type->declarations->at("sample_rate::default") == Value(1e6f));
            expect(type->declarations->at("mode::default") == Value("automatic"));
            expect(type->declarations->at("ppm::default") == Value(0.0));
            expect(type->declarations->at("corner::default") == Value(std::vector<double>{0., 1.}));
            expect(type->declarations->at("taps::default") == Value(std::vector<float>{1.f}));
            expect(type->declarations->at("input_chunk_size::default") == Value(gr::Size_t{1}));
            expect(type->declarations->at("disconnect_on_done::default") == Value(true));
            expect(!type->declarations->contains("unique_name::default"));
            expect(eq(Mixer::constructions, 0));
            expect(throws<std::runtime_error>([&] { std::ignore = registry.create("documented", {}); }));
        }
        const auto type = registry.describe("documented");
        expect(fatal(type.has_value()));
        auto first  = registry.create("documented", {});
        auto second = registry.create("documented", {});
        expect(eq(Mixer::constructions, 3));
        expect(first->metaInformation().empty());
        first->metaInformation()["description"] = std::string("application");
        expect(second->metaInformation().empty());
        expect(&first->typeDeclarations() == type->declarations.get());
        expect(eq(metaText(*type->declarations, "description"), std::string(Mixer::description)));
    };

    "metadata includes a reflected block's own description and an annotated member's fields"_test = [] {
        Mixer               mixer;
        const property_map& meta = mixer.typeDeclarations();
        expect(!Mixer::description.empty());
        expect(eq(metaText(meta, "description"), std::string(Mixer::description)));
        expect(eq(metaText(meta, "sample_rate::unit"), std::string("S/s")));
        expect(eq(metaText(meta, "sample_rate::documentation"), std::string("the input's rate")));
        expect(metaText(meta, "mode::enum_type").contains("Mode")) << metaText(meta, "mode::enum_type");
    };

    "metadata includes each update policy as declared, and every port key as topology"_test = [] {
        Exported            exported;
        const property_map& meta = exported.typeDeclarations();
        expect(eq(metaText(meta, "stopped_key::update_policy"), std::string("stopped")));
        expect(eq(metaText(meta, "n_inputs::update_policy"), std::string("topology")));
        expect(eq(metaText(meta, "n_outputs::update_policy"), std::string("topology"))) << "a port key also declared Stopped";
        expect(!meta.contains("plain_key::update_policy"));
    };

    "metadata includes the port collections and the limits of a reflected port key"_test = [] {
        Exported            exported;
        const property_map& meta = exported.typeDeclarations();
        expect(eq(metaText(meta, "n_inputs::port_count_for"), std::string("inputs")));
        expect(meta.contains("n_inputs::minimum") && meta.at("n_inputs::minimum") == Value(std::uint32_t{1}));
        expect(meta.contains("n_inputs::maximum") && meta.at("n_inputs::maximum") == Value(std::uint32_t{8}));
        const auto both = meta.find("n_outputs::port_count_for");
        expect(fatal(both != meta.end()));
        const gr::Tensor<Value>* names = both->second.get_if<gr::Tensor<Value>>();
        expect(fatal(names != nullptr));
        expect(eq(names->size(), 2UZ));
        expect((*names)[0UZ] == Value("outputs") && (*names)[1UZ] == Value("extras"));
        expect(!meta.contains("plain_key::port_count_for"));
    };

    "metadata includes each end of a key's predicates with whether it is excluded, the values of a OneOf and their text"_test = [] {
        Bounded             bounded;
        const property_map& meta = bounded.typeDeclarations();
        expect(meta.contains("cutoff::minimum") && meta.at("cutoff::minimum") == Value(0.f));
        expect(meta.contains("cutoff::minimum_excluded") && meta.at("cutoff::minimum_excluded") == Value(true));
        expect(meta.contains("cutoff::maximum") && meta.at("cutoff::maximum") == Value(0.5f));
        expect(meta.contains("cutoff::maximum_excluded") && meta.at("cutoff::maximum_excluded") == Value(false));
        expect(eq(metaText(meta, "cutoff::limits"), std::string("> 0 and <= 0.5")));
        const auto listed = meta.find("decimation::one_of");
        expect(fatal(listed != meta.end()));
        const gr::Tensor<std::uint32_t>* values = listed->second.get_if<gr::Tensor<std::uint32_t>>();
        expect(fatal(values != nullptr));
        expect(eq(values->size(), 3UZ));
        expect((*values)[0UZ] == 1U && (*values)[1UZ] == 2U && (*values)[2UZ] == 4U);
        expect(!meta.contains("decimation::minimum") && !meta.contains("decimation::maximum"));
        expect(eq(metaText(meta, "decimation::limits"), std::string("one of: 1, 2, 4")));
        expect(meta.contains("taps::minimum") && !meta.contains("taps::maximum"));
        expect(eq(metaText(meta, "taps::limits"), std::string(">= 1")));
        const auto enumerators = meta.find("taper::one_of");
        expect(fatal(enumerators != meta.end()));
        const gr::Tensor<Value>* names = enumerators->second.get_if<gr::Tensor<Value>>();
        expect(fatal(names != nullptr));
        expect(eq(names->size(), 2UZ));
        expect((*names)[0UZ] == Value("hann") && (*names)[1UZ] == Value("hamming")) << "OneOf on an enumeration lists the names";
        expect(eq(metaText(meta, "taper::limits"), std::string("one of: hann, hamming")));
        const auto choices = meta.find("taper::enum_values");
        expect(fatal(choices != meta.end()));
        const gr::Tensor<Value>* all = choices->second.get_if<gr::Tensor<Value>>();
        expect(fatal(all != nullptr));
        expect(eq(all->size(), 3UZ)) << "the enumeration's values stay whole";
        expect(!meta.contains("taper::minimum") && !meta.contains("taper::maximum"));
    };

    "metadata includes every key's type, a key that holds no value included"_test = [] {
        Exported            exported;
        const property_map& meta = exported.typeDeclarations();
        expect(eq(metaText(meta, "plain_key::type"), std::string("float32")));
        expect(eq(metaText(meta, "sample_count::type"), std::string(sizeof(std::size_t) == 8UZ ? "uint64" : "uint32"))) << "a std::size_t member in the platform's width";
        Mixer mixer;
        expect(eq(metaText(mixer.typeDeclarations(), "taps::type"), std::string("float32_vector"))) << "a list of any length";
        expect(eq(metaText(mixer.typeDeclarations(), "corner::type"), std::string("float64_vector[2]"))) << "a list of fixed length";
    };

    "the generated documentation lists the struct's settings"_test = [] {
        const std::string text = gr::blockDescription<StructTuner<float>>();
        expect(text.contains("sample_rate") && text.contains("level")) << text;
    };
};
