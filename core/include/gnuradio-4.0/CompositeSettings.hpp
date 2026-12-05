#ifndef GNURADIO_COMPOSITE_SETTINGS_HPP
#define GNURADIO_COMPOSITE_SETTINGS_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gnuradio-4.0/RecipeParameters.hpp>
#include <gnuradio-4.0/Settings.hpp>

namespace gr::settings::detail {

// an inner block where an input of the composite enters, with the inner blocks a stream from that input reaches
struct StreamEntry {
    SettingsBase*              entry = nullptr;
    std::vector<SettingsBase*> reached;
};

// the prefix of every inner tag key of the composite of that unique name
[[nodiscard]] std::string innerTagKeyPrefix(std::string_view compositeName);

// the inner block a binding's name path names: its settings and its name
struct InnerTarget {
    SettingsBase* settings = nullptr;
    std::string   blockName;
};

// finds the inner block of a binding's name path in the composite's graph as it stands, or says why it cannot
using InnerResolver = std::function<std::expected<InnerTarget, std::string>(std::span<const std::string> namePath)>;

// the settings one inner block receives from a call, and the parameters of the call behind each of its keys
struct InnerChanges {
    SettingsBase*                                                settings = nullptr;
    std::string                                                  blockName;
    property_map                                                 changes;
    std::map<std::string, std::vector<std::string>, std::less<>> parametersOf;
};

/**
 * @brief The parameters of a recipe composite: their declarations, the inner settings each derives, the values as
 * stored, and the record of the values a call gave.
 *
 * A call on the composite's settings that names a parameter passes five steps. Each parameter converts to its declared
 * type; each binding that reads a parameter of the call evaluates over the stored parameters with the call's in place;
 * each inner block checks the settings it receives. The own keys merge, each inner block merges its settings, and the
 * parameters are stored. A refusal before the merges changes nothing. The composite's own keys apply at the call, since
 * no work call reaches a composite.
 *
 * One mutex covers the parameters, their record, the tag keys and the stream entries. `set`, `check`,
 * `readParameters`, `record`, `couple`, `couplings`, `setStreamPaths` and `translateTag` take it and wait for
 * it, a worker's tag included. It is taken before any block's lock, the composite's own block included, and held from
 * the first step to the last, never across an inner block's apply: a set waits for each inner apply as `set` does, up
 * to its timeout, after it lets the mutex go.
 */
struct CompositeSettings {
    using Clock = std::chrono::steady_clock;

    CompositeSettings(std::vector<recipe::ParameterDeclaration> declarations, std::vector<recipe::Binding> bindings, std::vector<pmt::Value> values, const property_map& given, InnerResolver resolve);
    CompositeSettings(const CompositeSettings&)            = delete;
    CompositeSettings& operator=(const CompositeSettings&) = delete;

    [[nodiscard]] bool                     declares(std::string_view name) const noexcept;
    [[nodiscard]] bool                     namesParameter(const property_map& changes) const noexcept;
    [[nodiscard]] std::vector<std::string> parameterNames() const;
    [[nodiscard]] property_map             record() const;                                         // each parameter a call gave, at the value it gave
    void                                   couple(std::string_view parameter, std::string tagKey); // an empty key removes the coupling
    [[nodiscard]] property_map             couplings() const;                                      // each coupled parameter's tag key

    // a call that names a parameter, made at `calledAt`: a set checks and merges each block and finishes each inner block
    // as `set` does. A check stores nothing
    [[nodiscard]] std::expected<Values, Rejected> set(SettingsBase& own, const property_map& changes, Clock::time_point calledAt, Timeout timeout);
    [[nodiscard]] std::expected<void, Rejected>   check(SettingsBase& own, const property_map& changes);
    // each parameter asked, or every parameter when none is asked, at its value as stored
    [[nodiscard]] Values readParameters(std::span<const std::string> keys) const;

    // the stream paths through the composite named `compositeName`, set again when a port is exported or withdrawn:
    // where each input enters and what its stream reaches. The marks of an earlier call leave `innerBlocks`, every
    // inner block's settings
    void setStreamPaths(std::string_view compositeName, std::vector<StreamEntry> entries, std::span<SettingsBase* const> innerBlocks);
    // a tag that enters at `entry`: each parameter whose tag key it carries at a new value, through the five steps. An
    // inner block the stream reaches takes the inner tag keys returned; every other inner block merges at the call
    [[nodiscard]] property_map translateTag(const SettingsBase& entry, const property_map& tagMap);

private:
    struct Prepared {
        std::vector<pmt::Value>           trial;
        std::vector<std::string>          parameters; // the parameters of the call
        std::vector<detail::InnerChanges> inners;
    };
    struct Committed {
        std::vector<std::string>      parameters; // the parameters of the call
        Values                        stored;     // each of them as the call stored it
        std::optional<detail::Merged> own;
        struct Inner {
            detail::InnerChanges                    inner;
            std::expected<detail::Merged, Rejected> merged;   // for a nested composite, an empty merge or its commit's refusal
            std::vector<Committed>                  nested;   // a nested composite's commit, which its own composite finishes
            std::expected<Values, Rejected>         answer{}; // the finish's answer, or the commit's refusal, written by `set`
        };
        std::vector<Inner> inners;
    };

    std::vector<recipe::ParameterDeclaration> _declarations;
    std::vector<recipe::Binding>              _bindings;
    InnerResolver                             _resolve; // each derive finds the blocks it sets in the graph as it stands

    std::string              _tagKeyPrefix; // of every inner tag key of this composite
    std::vector<StreamEntry> _entries;      // under the composite lock

    mutable std::mutex       _lock;    // the composite lock: the parameters, their record and tag keys
    std::vector<std::string> _tagKeys; // the tag key that sets each parameter, empty for none
    std::vector<pmt::Value>  _parameters;
    ValueMap                 _record{};

    [[nodiscard]] std::optional<std::size_t> indexOf(std::string_view name) const noexcept;
    void                                     split(const property_map& changes, property_map& parameters, property_map& ownKeys) const;
    // under the composite lock, the steps that take no block lock: the conversions, the bindings and their inner blocks
    [[nodiscard]] std::expected<Prepared, Rejected> derive(const property_map& parameters) const;
    // the step after `derive`: each inner block checks the settings it receives
    [[nodiscard]] static std::expected<Prepared, Rejected> checkInners(Prepared prepared);
    void                                                   translateHeld(const SettingsBase& entry, const property_map& tagMap, property_map& changes, property_map& translated, std::vector<std::pair<SettingsBase*, detail::Merged>>& staged);
    // the own keys' check, under their block lock
    [[nodiscard]] static Rejected                    ownRefusals(SettingsBase& own, const property_map& ownKeys);
    [[nodiscard]] std::expected<Committed, Rejected> prepareAndCommit(SettingsBase& own, const property_map& changes);
    [[nodiscard]] static Values                      finishCommitted(SettingsBase& own, Committed& committed, Clock::time_point calledAt, Timeout timeout); // with the composite lock released
    [[nodiscard]] static Values                      compositeResult(const Committed& committed, const Values& ownAnswer);
};

} // namespace gr::settings::detail

#endif // GNURADIO_COMPOSITE_SETTINGS_HPP
