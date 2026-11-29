#include <gnuradio-4.0/Settings.hpp>

#include <gnuradio-4.0/CompositeSettings.hpp>

#include <gnuradio-4.0/Exception.hpp>

#include "SettingsHelpers.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <thread>
#include <tuple>
#include <utility>

namespace gr::settings {

using namespace detail;
using detail::BlockState;
using detail::CheckedCall;
using detail::Merged;
using detail::PendingChange;
using detail::PendingChanges;

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::string_view kWrittenOutsideApply = "assigned outside applySettings()"; // the value in force is written back
constexpr std::string_view kAssignedDirectly    = "assigned directly";                // in place of a value given at construction or by set()

constexpr std::string_view kUndeclared       = "unknown setting";
constexpr std::string_view kNoValue          = "no value";
constexpr std::string_view kReadOnly         = "read-only";
constexpr std::string_view kStatus           = "read-only status";                       // a member of the block's `Status`, which the block reports
constexpr std::string_view kPublishInApply   = "publish not allowed in applySettings()"; // the hook assigns the setting
constexpr std::string_view kPublishSetting   = "publish takes a Status value: applySettings() assigns a setting";
constexpr std::string_view kOnlyWhileStopped = "not allowed while running";
constexpr std::string_view kFromOwnHook      = "not allowed from the block's own settings hook"; // the setup would wait for itself

// a value convert() would return unchanged: a scalar of the declared type, a map, or a text with no enumerator to match
[[nodiscard]] bool holdsDeclaredType(const Declaration& declaration, const pmt::Value& value) {
    using enum pmt::Value::ContainerType;
    switch (declaration.type.container) {
    case Scalar: return value.container_type() == Scalar && value.value_type() == declaration.type.element;
    case String: return value.is_string() && declaration.enumType.empty();
    case Map: return value.is_map();
    default: return false;
    }
}

// the map's key string is built only for a key the map lacks
template<typename TMap, typename TValue>
void assignAt(TMap& map, std::string_view key, TValue value) {
    if (const auto it = map.find(key); it != map.end()) {
        it->second = std::move(value);
    } else {
        map.emplace(std::string(key), std::move(value));
    }
}

// the message of what a block's hook threw, `unknown` for a throw that carries none; none when the hook returns
template<typename THook>
[[nodiscard]] std::optional<std::string> thrownBy(THook&& hook, std::string_view unknown) {
    try {
        std::forward<THook>(hook)();
    } catch (const gr::exception& thrown) { // the reason alone, without the place the hook threw it
        return thrown.message;
    } catch (const std::exception& thrown) {
        return thrown.what();
    } catch (...) {
        return std::string(unknown);
    }
    return std::nullopt;
}

// each key sent, pending for `cause`
[[nodiscard]] Values pendingFor(const ValueMap& sent, std::string_view cause) {
    Values values;
    for (const auto& [key, _] : sent) {
        values.insert_or_assign(key, Value{.state = Value::State::pending, .value = {}, .reason = std::string(cause)});
    }
    return values;
}

} // namespace

bool sameValue(const pmt::Value& left, const pmt::Value& right) {
    if (left.is_map()) { // member by member, so a not-a-number inside a map compares as one at the top level does
        const pmt::Value::Map* leftMap  = left.get_if<pmt::Value::Map>();
        const pmt::Value::Map* rightMap = right.get_if<pmt::Value::Map>();
        return leftMap != nullptr && rightMap != nullptr && leftMap->size() == rightMap->size() && std::ranges::all_of(*leftMap, [rightMap](const auto& entry) {
            const auto other = rightMap->find(entry.first);
            return other != rightMap->end() && sameValue(entry.second, other->second);
        });
    }
    if (left == right) {
        return true;
    }
    bool same = false;
    pmt::ValueVisitor([&right, &same]<typename T>(const T& stored) {
        if constexpr (is_tensor<T>) {
            const T* other = right.get_if<T>();
            if constexpr (std::same_as<typename T::value_type, pmt::Value>) { // a list of values, each compared as a value
                same = other != nullptr && std::ranges::equal(stored.extents(), other->extents()) && std::ranges::equal(stored, *other, [](const pmt::Value& one, const pmt::Value& two) { return sameValue(one, two); });
            } else {
                same = other != nullptr && std::ranges::equal(stored.extents(), other->extents()) && std::ranges::equal(stored, *other, detail::sameNumber<typename T::value_type>);
            }
        } else if constexpr (SettingScalar<T>) {
            const T* other = right.get_if<T>();
            same           = other != nullptr && detail::sameNumber(stored, *other);
        }
    }).visit(left);
    return same;
}

Rejection invalidEntry(std::string key, std::string_view reason) { return Rejection{.key = std::move(key), .reason = std::string(reason)}; }

std::optional<std::string_view> detail::keyOfField(const DeclarationTable& table, void* block, const void* field) {
    for (const auto& [name, declaration] : table.keys) {
        if (declaration.fieldAddress != nullptr && declaration.fieldAddress(block) == field) {
            return name;
        }
    }
    return std::nullopt;
}

namespace {

// the refusal of a port count that would move an exported port or remove a port an edge holds, or none
std::optional<std::string> heldPortRefusal(const GraphLink* link, const Declaration& declaration, std::size_t count) {
    if (link == nullptr) {
        return std::nullopt;
    }
    for (const std::string& collection : declaration.portCollections) {
        if (std::optional<std::string> port = link->edgeAtOrPast(collection, count); port) {
            return std::format("port in use: {}", *port);
        }
    }
    return std::nullopt;
}

} // namespace

} // namespace gr::settings

namespace gr {

using namespace gr::settings;
using namespace gr::settings::detail;

// `_hookBatch` is set for the run of the apply hook alone, which runs on the applying thread
bool SettingsBase::inApplyHook() const noexcept { return _hookBatch != nullptr && appliesHere(); }

bool SettingsBase::appliesHere() const noexcept { return _applyingThread == std::this_thread::get_id(); }

void SettingsBase::awaitApply(Lock& lock) const {
    assert(!appliesHere() && "a settings hook calls its own block's settings");
    _settled.wait(lock, [this] { return _applying == nullptr; });
}

bool SettingsBase::lockedOrApplying() const {
    const Lock lock(_lock, std::try_to_lock);
    return !lock.owns_lock() || _applying != nullptr;
}

std::vector<std::pair<std::string_view, std::size_t>> SettingsBase::unsizedCollectionSizes() const {
    std::vector<std::pair<std::string_view, std::size_t>> sizes;
    for (const auto& [collection, sizeOf] : _table.collectionSizes) {
        const bool sized = std::ranges::any_of(_table.keys, [&collection](const auto& entry) { return std::ranges::contains(entry.second.portCollections, collection); });
        if (!sized && _table.collectionResizes.contains(collection)) {
            sizes.emplace_back(collection, sizeOf(_block));
        }
    }
    return sizes;
}

void SettingsBase::refreshReadsTags() { _readsTags.store(!_couplings.empty() || !_innerTagKeys.empty() || _compositeEntry.load() != nullptr, std::memory_order_release); }

void SettingsBase::restoreWritableFields(const ValueMap& fields) {
    for (const auto& [name, declaration] : _table.keys) {
        if (declaration.source != DeclarationSource::reflected || declaration.writeField == nullptr || declaration.isFixed()) {
            continue;
        }
        const auto inForce = _inForce.find(name);
        const auto field   = fields.find(name);
        if (inForce != _inForce.end() && field != fields.end() && !sameValue(inForce->second, field->second)) {
            notify(NotificationLevel::error, NotificationKind::failed, name, kWrittenOutsideApply);
            std::ignore = writeField(declaration, inForce->second);
        }
    }
}

SettingsBase::SettingsBase(const DeclarationTable& table, void* block, property_map constructedWith) : _table(table), _block(block), _constructedWith(std::move(constructedWith)) {
    for (const auto& [name, declaration] : _table.keys) {
        if (declaration.source == DeclarationSource::core) {
            _coreFields.insert_or_assign(name, declaration.defaultValue);
        }
    }
}

SettingsBase::SettingsBase(SettingsBase&& other, void* block) noexcept : _table(other._table), _block(block) {
    _constructedWith = std::move(other._constructedWith);
    _coreFields      = std::move(other._coreFields);
    _inForce         = std::exchange(other._inForce, ValueMap{});
    _pending         = std::move(other._pending);
    _applying        = std::exchange(other._applying, nullptr);
    _record          = std::move(other._record);
    _nextBatch       = other._nextBatch;
    _applyingBatch   = other._applyingBatch;
    _appliedBatch    = other._appliedBatch;
    _failures        = std::move(other._failures);
    _published       = std::move(other._published);
    _couplings       = std::move(other._couplings);
    _ownLevel.store(other._ownLevel.load(std::memory_order_relaxed), std::memory_order_relaxed);
    _state          = other._state;
    _storedDefaults = std::move(other._storedDefaults);
    _setUp.store(other._setUp.load(std::memory_order_relaxed), std::memory_order_relaxed);
    _notReady  = std::move(other._notReady);
    _graphLink = std::exchange(other._graphLink, nullptr);
    _schedulerLink.store(other._schedulerLink.exchange(nullptr), std::memory_order_release);
    _runBatch = other._runBatch;
    _runKeys  = std::move(other._runKeys);
    _hasWork.store(other._hasWork.load(std::memory_order_relaxed), std::memory_order_relaxed);
    _toForward = std::move(other._toForward);
    _composite = std::exchange(other._composite, nullptr);
    _compositeEntry.store(other._compositeEntry.exchange(nullptr));
    _innerTagKeys = std::move(other._innerTagKeys);
    _readsTags.store(other._readsTags.exchange(false));
}

std::optional<pmt::Value> SettingsBase::readField(const Declaration& declaration) const {
    if (declaration.readField != nullptr) {
        return declaration.readField(_block);
    }
    if (declaration.source == DeclarationSource::core) {
        if (const auto it = _coreFields.find(declaration.name); it != _coreFields.end()) {
            return it->second;
        }
    }
    return std::nullopt;
}

bool SettingsBase::writeField(const Declaration& declaration, const pmt::Value& value) {
    if (declaration.writeField != nullptr) {
        return declaration.writeField(_block, value);
    }
    if (declaration.source == DeclarationSource::core) {
        assignAt(_coreFields, declaration.name, value);
        return true;
    }
    return false;
}

ValueMap SettingsBase::readFields(bool fixed) const {
    ValueMap fields;
    for (const auto& [name, declaration] : _table.keys) {
        if (declaration.readField != nullptr && declaration.isFixed() == fixed) {
            fields.insert_or_assign(name, declaration.readField(_block));
        }
    }
    if (!fixed) {
        fields.insert(_coreFields.begin(), _coreFields.end());
    }
    return fields;
}

ValueMap SettingsBase::sourceBeforeInit() const {
    ValueMap source = readFields(false);
    source.merge(readFields(true));
    for (const auto& [key, sent] : _constructedWith) {
        const Declaration* declaration = _table.find(key);
        if (declaration == nullptr || declaration->isReadOnly()) {
            continue;
        }
        if (std::expected<pmt::Value, std::string> converted = convert(*declaration, sent)) {
            source.insert_or_assign(std::string(key), std::move(*converted));
        }
    }
    return source;
}

std::optional<pmt::Value> SettingsBase::heldValue(std::string_view key) const {
    if (const auto published = _published.find(key); published != _published.end()) {
        return published->second.value;
    }
    if (const Declaration* declaration = _table.find(key); declaration != nullptr && declaration->isFixed()) {
        return readField(*declaration);
    }
    const auto inForce = _inForce.find(key);
    return inForce != _inForce.end() ? std::optional(inForce->second) : std::nullopt;
}

// a write is a change when it differs from the value a read returns
bool SettingsBase::holdsInForce(std::string_view key, const pmt::Value& value) const {
    const std::optional<pmt::Value> held = heldValue(key);
    return held && sameValue(*held, value);
}

void SettingsBase::storeInForceAsDefaults() {
    if (!ready().has_value()) { // a block that is not ready holds no values to keep
        return;
    }
    const std::lock_guard lock(_lock);
    storeDefaults(_inForce, property_map{});
}

property_map SettingsBase::setStaged(const property_map& changes) {
    if (set(changes, settings::noWait)) {
        return {};
    }
    return changes;
}

std::optional<property_map> SettingsBase::getStored(std::span<const std::string> keys) const {
    const std::lock_guard lock(_lock);
    property_map          stored;
    for (const auto& [key, value] : _storedDefaults) {
        if (keys.empty() || std::ranges::find(keys, key) != keys.end()) {
            stored.insert_or_assign(std::pmr::string(key), value);
        }
    }
    if (!keys.empty() && stored.size() != keys.size()) {
        return std::nullopt;
    }
    return stored;
}

std::optional<pmt::Value> SettingsBase::getStored(const std::string& key) const {
    const std::lock_guard lock(_lock);
    if (const auto it = _storedDefaults.find(key); it != _storedDefaults.end()) {
        return it->second;
    }
    return std::nullopt;
}

property_map SettingsBase::pendingValues() const {
    const std::lock_guard lock(_lock);
    property_map          pending;
    for (const auto& [key, change] : _pending.keys) {
        pending.insert_or_assign(std::pmr::string(key), change.value);
    }
    return pending;
}

std::optional<NotificationLevel> SettingsBase::threshold() const {
    const std::uint8_t own = _ownLevel.load(std::memory_order_relaxed);
    if (own == static_cast<std::uint8_t>(NotificationLevel::off)) {
        return std::nullopt;
    }
    if (own != kNoLevel) {
        return static_cast<NotificationLevel>(own);
    }
    const SchedulerLink*                   link      = _schedulerLink.load(std::memory_order_acquire);
    const std::optional<NotificationLevel> inherited = link != nullptr ? link->level() : std::nullopt;
    if (inherited == NotificationLevel::off) {
        return std::nullopt;
    }
    // a block with no scheduler inherits no level and uses warning, a top-level scheduler's default
    return inherited.value_or(NotificationLevel::warning);
}

bool SettingsBase::passes(NotificationLevel level) const {
    const std::optional<NotificationLevel> limit = threshold();
    return limit && level >= std::min(*limit, NotificationLevel::error);
}

void SettingsBase::notify(NotificationLevel level, NotificationKind what, std::string_view key, std::string_view reason) const {
    const std::optional<NotificationLevel> limit = threshold();
    if (!limit || level < std::min(*limit, NotificationLevel::error)) {
        return;
    }
    Notification notification{.level = level, .what = what, .block = uniqueName(), .key = std::string(key), .reason = std::string(reason)};
    if (!key.empty() && !_table.find(key)) {
        notification.key    = {};
        notification.reason = std::format("{}: {}", key, reason);
    }
    SchedulerLink* link = _schedulerLink.load(std::memory_order_acquire);
    if (link == nullptr) { // a block with no scheduler has no queue, so the default reader prints on this thread
        printNotification(notification);
        return;
    }
    link->push(std::move(notification));
    link->wake();
}

std::expected<void, Rejected> SettingsBase::init() {
    Lock lock(_lock);
    if (appliesHere()) {
        return std::unexpected(Rejected{invalidEntry({}, kFromOwnHook)});
    }
    awaitApply(lock);                   // a setup under way on another thread ends first
    if (_setUp || !_notReady.empty()) { // a block that is not ready waits for a `set`, which judges it again
        return {};
    }
    SetUpVerdict verdict = setUpWith(lock, {}, true);
    if (verdict.entries.empty()) {
        return {};
    }
    if (!verdict.notReady) {
        return std::unexpected(std::move(verdict.entries));
    }
    _notReady = std::move(verdict.entries);
    return {};
}

SetUpVerdict SettingsBase::setUpWith(Lock& lock, const property_map& changes, bool store) {
    describeBlock();
    _inForce                = readFields(false);
    const ValueMap declared = _inForce;
    property_map   given    = _constructedWith;
    for (const auto& [key, value] : changes) {
        given.insert_or_assign(key, value);
    }
    KeySet givenKeys;
    for (const auto& [key, _] : given) {
        givenKeys.emplace(key);
    }
    Rejected notReady = notReadyAtSetUp(declared, givenKeys);
    // the check of the whole state runs whether or not the block was built with values
    std::expected<CheckedCall, Rejected> checked = checkChanges(given);
    if (!checked) {
        // the values given are at fault unless the declared defaults alone are refused for the same reasons
        if (const std::expected<CheckedCall, Rejected> defaultsAlone = checkChanges({}); defaultsAlone || defaultsAlone.error() != checked.error()) {
            return SetUpVerdict{.entries = std::move(checked.error())};
        }
        notReady.insert(notReady.end(), checked.error().begin(), checked.error().end());
    }
    if (!notReady.empty()) {
        return SetUpVerdict{.entries = std::move(notReady), .notReady = true};
    }
    if (!store) {
        return {};
    }
    Merged merged = merge(*checked, false, false);
    if (Rejected failed = apply(lock); !failed.empty()) {
        return SetUpVerdict{.entries = std::move(failed)};
    }
    storeStatus(changedStatus()); // a host's first read returns the values the block was built with
    _setUp = true;
    _notReady.clear();
    // the apply ran before the block was set up and left the flag raised; only a change made since keeps it
    _hasWork.store(!_pending.empty(), std::memory_order_release);
    storeDefaults(declared, changes);
    return SetUpVerdict{.merged = std::move(merged)};
}

// each declared default of a key not given that its own range refuses, and each field that no caller gave and that
// differs from the value a default-constructed `Settings` holds: it was assigned before the setup, from outside the
// block or by its constructor, and the value would bypass the check and the record
Rejected SettingsBase::notReadyAtSetUp(const ValueMap& declared, const KeySet& givenKeys) const {
    Rejected notReady = refusedDefaults(givenKeys);
    KeySet   assigned;
    for (const auto& [key, constructed] : structDefaults()) {
        const auto field = declared.find(key);
        if (!givenKeys.contains(key) && field != declared.end() && !sameValue(field->second, constructed)) {
            assigned.insert(key);
        }
    }
    std::erase_if(notReady, [&assigned](const Rejection& entry) { return assigned.contains(entry.key); });
    for (const std::string& key : assigned) {
        notReady.push_back(invalidEntry(key, std::string(kAssignedDirectly)));
    }
    return notReady;
}

// the setup's apply left in force the fields it read, and nothing has run since. A reset returns to the values the
// block was built with, so a call's value that made the block ready is no default
void SettingsBase::storeDefaults(const ValueMap& declared, const property_map& changes) {
    ValueMap defaults = _inForce;
    for (const auto& [key, _] : changes) {
        if (const auto it = declared.find(std::string_view(key)); it != declared.end() && !_constructedWith.contains(key)) {
            defaults.insert_or_assign(it->first, it->second);
        }
    }
    _storedDefaults.clear();
    for (auto& [key, value] : defaults) {
        if (const Declaration* declaration = _table.find(key); declaration != nullptr && !declaration->isReadOnly()) {
            _storedDefaults.insert_or_assign(key, std::move(value));
        }
    }
}

std::expected<void, Rejected> SettingsBase::ready() {
    const auto heldBack = [this]() -> std::expected<void, Rejected> {
        const std::lock_guard lock(_lock);
        if (!_notReady.empty()) {
            return std::unexpected(_notReady);
        }
        return {};
    };
    if (_setUp.load(std::memory_order_acquire)) { // a work call's test, which takes no lock
        return {};
    }
    return init().and_then(heldBack);
}

bool SettingsBase::heldNotReady() const {
    const std::lock_guard lock(_lock);
    return !_notReady.empty();
}

Rejected SettingsBase::refusedDefaults(const KeySet& given) const {
    Rejected refused;
    for (const auto& [name, declaration] : _table.keys) {
        const auto inForce = _inForce.find(name);
        if (declaration.source != DeclarationSource::reflected || declaration.isReadOnly() || given.contains(name) || inForce == _inForce.end()) {
            continue;
        }
        if (const std::optional<std::string> refusal = refuseByLimits(declaration, inForce->second); refusal) {
            refused.push_back(invalidEntry(name, std::format("default {}", *refusal)));
        }
    }
    return refused;
}

// the value a check reads for a key the call does not send: the pending change, the change being applied, else the value
// in force
std::optional<pmt::Value> SettingsBase::valueBeforeCall(std::string_view key) const {
    if (const auto it = _pending.keys.find(key); it != _pending.keys.end()) {
        return it->second.value;
    }
    if (_applying != nullptr) {
        if (const auto it = _applying->keys.find(key); it != _applying->keys.end()) {
            return it->second.value;
        }
    }
    if (const auto it = _inForce.find(key); it != _inForce.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::expected<void, Rejected> SettingsBase::runCheck(const ValueMap& converted) const {
    ValueMap proposed = converted;
    for (const auto& [name, declaration] : _table.keys) {
        if (declaration.isReadOnly() || proposed.contains(name)) {
            continue;
        }
        if (std::optional<pmt::Value> value = valueBeforeCall(name); value) {
            proposed.emplace(name, std::move(*value));
        }
    }
    const std::optional<Refused> refused = runCheckHook(proposed);
    if (!refused || refused->entries.empty()) {
        return {};
    }
    Rejected entries;
    for (const Refused::Entry& entry : refused->entries) {
        const std::optional<std::string_view> member = entry.field != nullptr ? keyOfField(_table, _block, entry.field) : std::nullopt;
        assert((member || entry.field == nullptr || !entry.key.empty()) && "a refusal names a setting member of its own block");
        entries.push_back(invalidEntry(member ? std::string(*member) : std::string(entry.key), entry.reason));
    }
    return std::unexpected(std::move(entries));
}

// a scheduler set up at its start has not run yet: its setup judges each value alone, never as a change while running
bool SettingsBase::runsOrStarts() const { return _setUp && (_state == BlockState::running || _state == BlockState::paused || _state == BlockState::starting); }

std::expected<CheckedCall, Rejected> SettingsBase::checkChanges(const property_map& changes) {
    Rejected    entries;
    CheckedCall checked = convertChanges(changes, entries);
    holdToRunRules(checked, entries);
    // a call refused only for keys that wait for a stop is still judged by the check hook, so that the one refusal also
    // gives a reason the value has in any state
    const bool onlyWhileStopped = std::ranges::all_of(entries, [](const Rejection& entry) { return entry.reason == kOnlyWhileStopped; });
    if (!entries.empty() && !onlyWhileStopped) {
        return std::unexpected(std::move(entries));
    }
    if (_table.hasCheckHook) {
        Rejected refused = checkHookRefusals(checked.converted);
        std::ranges::move(refused, std::back_inserter(entries));
    }
    if (!entries.empty()) {
        return std::unexpected(std::move(entries));
    }
    return checked;
}

CheckedCall SettingsBase::convertChanges(const property_map& changes, Rejected& entries) const {
    CheckedCall checked{.stateNoted = _state};
    // a value no state takes, sent to a key that waits for a stop while the block runs, is refused for the stop and for
    // the value at once, so that one change of the call and one stop serve the caller; an unchanged key waits for nothing
    const auto refuseValue = [this, &entries](std::string_view key, const Declaration& declaration, const pmt::Value* converted, std::string reason) {
        const auto inForce   = _inForce.find(key);
        const bool unchanged = converted != nullptr && inForce != _inForce.end() && sameValue(inForce->second, *converted);
        if (runsOrStarts() && (declaration.isPortKey() || declaration.atStart()) && !unchanged) {
            entries.push_back(invalidEntry(std::string(key), kOnlyWhileStopped));
        }
        entries.push_back(invalidEntry(std::string(key), reason));
    };
    for (const auto& [key, sent] : changes) {
        const Declaration* declaration = _table.find(key);
        if (declaration == nullptr) {
            entries.push_back(invalidEntry(std::string(key), kUndeclared));
            continue;
        }
        if (declaration->isReadOnly()) {
            entries.push_back(invalidEntry(std::string(key), declaration->isReported() ? kStatus : kReadOnly));
            continue;
        }
        std::expected<pmt::Value, std::string> converted = convert(*declaration, sent);
        if (!converted) {
            refuseValue(key, *declaration, nullptr, std::move(converted.error()));
            continue;
        }
        // a value a caller gives meets the limits even when it equals the one in force, which may be a default outside them
        if (std::optional<std::string> refusal = refuseByLimits(*declaration, *converted); refusal) {
            refuseValue(key, *declaration, &*converted, std::move(*refusal));
            continue;
        }
        checked.converted.emplace(std::string(key), std::move(*converted));
    }
    for (const auto& [key, _] : checked.converted) {
        checked.given.insert(key);
    }
    return checked;
}

// a key that waits for a stop is refused while the block runs, a port count must be a size that removes no port an edge
// holds and leaves an exported collection as it is, and either kind of key unchanged leaves the call
void SettingsBase::holdToRunRules(CheckedCall& checked, Rejected& entries) const {
    const bool running = runsOrStarts();
    std::erase_if(checked.converted, [&](const auto& entry) {
        const auto& [key, value]       = entry;
        const Declaration& declaration = *_table.find(key);
        if (!declaration.isPortKey() && !declaration.atStart()) {
            return false;
        }
        const auto inForce = _inForce.find(key);
        if (inForce != _inForce.end() && sameValue(inForce->second, value) && (declaration.isPortKey() || running)) {
            checked.given.erase(key);
            return true;
        }
        if (running) {
            entries.push_back(invalidEntry(key, kOnlyWhileStopped));
            return false;
        }
        if (declaration.atStart()) {
            return false;
        }
        const std::optional<std::uint64_t> count = settings::detail::losslessAs<std::uint64_t>(value);
        if (!count) {
            entries.push_back(invalidEntry(key, "not a whole number >= 0"));
            return false;
        }
        if (!std::in_range<std::size_t>(*count)) {
            entries.push_back(invalidEntry(key, std::format("out of range [0, {}]: {}", std::numeric_limits<std::size_t>::max(), *count)));
            return false;
        }
        if (std::optional<std::string> inUse = heldPortRefusal(_graphLink, declaration, static_cast<std::size_t>(*count)); inUse) {
            entries.push_back(invalidEntry(key, *inUse));
            return false;
        }
        checked.changesPorts = true;
        return false;
    });
}

// the check hook runs when the call changes a key, and at the setup, where every setting that holds a value is changed so
// that a rule over several keys checks them all. A refusal that names no key is reported against each key the call
// changes; the setup's stays against the block
Rejected SettingsBase::checkHookRefusals(const ValueMap& converted) const {
    const bool atSetUp = !_setUp;
    const auto changes = [this](const std::string& key, const pmt::Value& value) {
        const std::optional<pmt::Value> current = valueBeforeCall(key);
        return !current || !sameValue(*current, value);
    };
    if (!atSetUp && std::ranges::none_of(converted, [&changes](const auto& entry) { return changes(entry.first, entry.second); })) {
        return {};
    }
    // a check may call a design that throws on a wrong value: the throw is its refusal naming no setting
    std::expected<void, Rejected> verdict;
    if (const std::optional<std::string> thrown = thrownBy([&] { verdict = runCheck(converted); }, "exception in checkSettings()"); thrown) {
        verdict = std::unexpected(Rejected{invalidEntry({}, *thrown)});
    }
    if (verdict) {
        return {};
    }
    if (atSetUp) {
        return std::move(verdict.error());
    }
    Rejected spread;
    for (Rejection& entry : verdict.error()) {
        if (!entry.key.empty()) {
            spread.push_back(std::move(entry));
            continue;
        }
        for (const auto& [key, value] : converted) {
            if (changes(key, value)) {
                spread.push_back(invalidEntry(key, entry.reason));
            }
        }
    }
    return spread;
}

Merged SettingsBase::merge(const CheckedCall& checked, bool fromTag, bool reset) {
    const bool waking = !fromTag && !checked.converted.empty() && _state == BlockState::running;
    for (const auto& [key, value] : checked.converted) {
        settings::detail::PendingChange& pending = _pending.keys[key];
        pending.value                            = value;
        pending.given                            = pending.given && !fromTag; // a tag's value replaces a caller's value and its mark
    }
    for (const std::string& key : checked.given) {
        _pending.keys[key].given = true;
    }
    if (reset) {
        _pending.reset = true;
    }
    _pending.recheck = _pending.recheck || (_applying != nullptr && _table.hasCheckHook);
    if (!checked.converted.empty() || reset) {
        _hasWork.store(true, std::memory_order_release);
    }
    return Merged{.sent = checked.converted, .batch = _nextBatch, .graphLink = _graphLink, .schedulerLink = _schedulerLink.load(std::memory_order_acquire), .stateNoted = checked.stateNoted, .waking = waking, .changesPorts = checked.changesPorts};
}

std::expected<Merged, Rejected> SettingsBase::checkAndMerge(const property_map& changes, const KeySet* tagSets, bool reset) {
    const std::lock_guard lock(_lock);
    return checkAndMergeHeld(changes, tagSets, reset);
}

std::expected<Merged, Rejected> SettingsBase::checkAndMergeHeld(const property_map& changes, const KeySet* tagSets, bool reset) {
    std::expected<CheckedCall, Rejected> checked = checkChanges(changes);
    if (!checked) {
        return std::unexpected(std::move(checked.error()));
    }
    if (tagSets != nullptr) { // a tag's value follows the stream and makes no key given; a reset tag's defaults are no key it sets
        std::erase_if(checked->given, [tagSets](const std::string& key) { return tagSets->contains(key); });
    }
    return merge(*checked, tagSets != nullptr, reset);
}

std::optional<SettingsBase::Lock> SettingsBase::applyAtCall(const Merged& merged) {
    // no work call reaches a subgraph, so its own keys apply at the call whatever its state
    if (!merged.changesPorts && (merged.graphLink != nullptr || merged.stateNoted == BlockState::running) && !_table.isSubgraph) {
        return std::nullopt;
    }
    Lock lock(_lock);
    if (_applying == nullptr) {
        std::ignore = apply(lock);
    }
    return std::optional<Lock>(std::move(lock));
}

Rejected SettingsBase::apply(Lock& lock, bool takesLaterMerges) {
    Rejected   failedKeys;
    GraphLink* relist = nullptr;
    do {
        Rejected failedHere = applyBatch(lock, relist);
        std::ranges::move(failedHere, std::back_inserter(failedKeys));
    } while (takesLaterMerges && _setUp && !_pending.empty());
    if (relist != nullptr) {
        lock.unlock();
        relist->refreshPorts();
        lock.lock();
    }
    return failedKeys;
}

// one batch's apply, from its take to its record
struct SettingsBase::AppliedBatch {
    std::uint64_t                                   number = 0U;
    bool                                            atInit = false;
    ValueMap                                        oldFields{};
    PendingChanges                                  taken{};
    std::map<std::string, std::string, std::less<>> failed{};
    KeySet                                          written{};
    ValueMap                                        before{}; // each field's value before the batch
    property_map                                    changedValues{};
    property_map                                    forwards{};
    std::map<std::string, std::string, std::less<>> hookFailures{};
    std::optional<std::string>                      thrown{};
    std::expected<void, Rejected>                   verdict{};
    bool                                            hookRan      = false;
    bool                                            portsResized = false;
    KeySet                                          assigned{};
    KeySet                                          takenBack{};
    KeySet                                          namesOther{}; // the failed keys whose reason names the key at fault

    // the setup's refusal names the key the block failed, as a refused constructed value does, and not every setting the
    // setup takes back with it
    [[nodiscard]] bool reports(const std::string& failedKey) const { return !atInit || namesOther.size() == failed.size() || !namesOther.contains(failedKey); }
};

Rejected SettingsBase::applyBatch(Lock& lock, GraphLink*& relist) {
    if (_pending.empty() && _setUp) {
        _hasWork.store(false, std::memory_order_release);
        return {};
    }
    AppliedBatch batch{.number = _nextBatch++, .atInit = !_setUp};
    _applyingBatch = batch.number;
    if (!batch.atInit) { // a field the block wrote outside its apply hook takes back its value in force
        restoreWritableFields(readFields(false));
    }
    batch.oldFields    = readFields(false);
    batch.taken        = std::exchange(_pending, {});
    const bool refused = batch.taken.recheck && !batch.atInit && refusedOnRecheck(batch);
    _applying          = &batch.taken;
    _applyingThread    = std::this_thread::get_id();

    if (!refused) {
        writeBatch(batch);
    }
    batch.hookRan = !batch.changedValues.empty() && _table.hasApplyHook;
    if (batch.hookRan) {
        runApplyHook(lock, batch);
    }
    if (batch.hookRan && _table.applyTakesSettings) {
        findAssigned(batch);
    }
    takeBackFailures(batch);
    // the initialization's apply sees every setting changed, so a hook that forwards on a change would name every value
    // it forwards, and a graph of such blocks would start with one tag from each that no caller asked for
    if (!batch.thrown && batch.hookFailures.empty() && !batch.atInit) {
        for (auto& [key, value] : batch.forwards) {
            _toForward.insert_or_assign(key, std::move(value));
        }
    }
    if (batch.taken.reset && !refused) {
        lock.unlock();
        const std::optional<std::string> resetThrown = thrownBy([this] { runResetHook(); }, "exception in reset()");
        lock.lock();
        if (resetThrown) {
            notify(NotificationLevel::error, NotificationKind::failed, {}, *resetThrown);
        }
    }

    _applying       = nullptr;
    _applyingThread = {};
    _inForce        = readFields(false); // what the batch, the hooks and the take-back wrote
    recordBatch(batch);
    if (!batch.atInit && passes(NotificationLevel::info)) { // the values a block is built with are no change a watcher follows
        notifyChanges(batch);
    }
    _appliedBatch = std::max(_appliedBatch, batch.number);
    // a block used alone whose init() failed keeps _hasWork raised; its next work call runs init() again
    _hasWork.store(!_pending.empty() || !_setUp, std::memory_order_release);

    Rejected failedKeys;
    for (const auto& [key, reason] : batch.failed) {
        if (batch.reports(key)) {
            failedKeys.push_back(Rejection{.key = key, .reason = reason});
        }
    }
    // a port key's apply, or a hook's resize, moves the ports the graph lists
    const bool portKeyApplied = !batch.atInit && std::ranges::any_of(batch.taken.keys, [this](const auto& entry) {
        const Declaration* declaration = _table.find(entry.first);
        return declaration != nullptr && declaration->isPortKey();
    });
    if (batch.portsResized || portKeyApplied) {
        relist = _graphLink;
    }
    _settled.notify_all();
    return failedKeys;
}

// the check over the values the apply before left in force; a refusal fails every key of the batch, by the path a failed
// apply's keys take, and writes nothing
bool SettingsBase::refusedOnRecheck(AppliedBatch& batch) const {
    ValueMap values;
    for (const auto& [key, change] : batch.taken.keys) {
        values.emplace(key, change.value);
    }
    const Rejected refusals = checkHookRefusals(values);
    if (refusals.empty()) {
        return false;
    }
    for (const auto& [key, _] : batch.taken.keys) {
        const auto own = std::ranges::find(refusals, key, &Rejection::key);
        batch.failed.insert_or_assign(key, own != refusals.end() ? own->reason : std::format("{}: {}", refusals.front().key, refusals.front().reason));
    }
    return true;
}

void SettingsBase::writeBatch(AppliedBatch& batch) {
    for (const auto& [key, change] : batch.taken.keys) {
        if (const Declaration* declaration = _table.find(key); declaration != nullptr && writeField(*declaration, change.value)) {
            batch.written.insert(key);
        } else {
            batch.failed.insert_or_assign(key, std::format("field type mismatch: {}", change.value));
        }
    }
    // at the initialization every setting is written and changed, with no value before
    if (batch.atInit) {
        for (const auto& [key, value] : batch.oldFields) {
            if (const Declaration* declaration = _table.find(key); declaration != nullptr && !declaration->isReadOnly() && !batch.failed.contains(key)) {
                batch.written.insert(key);
            }
        }
    }
    batch.before = batch.oldFields;
    for (const std::string& key : batch.written) {
        const std::optional<pmt::Value> now = readField(*_table.find(key));
        const auto                      old = batch.before.find(key);
        if (now && (batch.atInit || old == batch.before.end() || !sameValue(old->second, *now))) {
            batch.changedValues.insert_or_assign(std::pmr::string(key), *now);
        }
    }
}

void SettingsBase::runApplyHook(Lock& lock, AppliedBatch& batch) {
    const std::vector<std::pair<std::string_view, std::size_t>> unsizedBefore = unsizedCollectionSizes();
    _hookBatch                                                                = &batch;
    // the block's fields are written by the applying thread alone, so the hook runs without the lock; a call on another
    // thread reads, checks and merges meanwhile, and the hook's own calls take the lock
    lock.unlock();
    batch.thrown = thrownBy(
        [&] {
            if (_table.applyTakesSettings) {
                runSettingsApplyHook(batch.changedValues, batch.atInit ? nullptr : &batch.before);
            } else {
                batch.verdict = runMembersApply(batch.changedValues);
            }
        },
        "exception in applySettings()");
    lock.lock();
    _hookBatch = nullptr;
    // the block's port list follows a collection only where a port key sizes it, so the hook's resize of any other
    // collection fails the batch, and the collection takes back its size. A growth may have moved the ports, whose
    // addresses the port list holds: the graph lists them again
    for (const auto& [collection, size] : unsizedBefore) {
        if (_table.collectionSizes.find(collection)->second(_block) != size) {
            _table.collectionResizes.find(collection)->second(_block, size);
            batch.thrown       = batch.thrown.value_or(std::format("port collection '{}': resized by applySettings() without PortCountFor", collection));
            batch.portsResized = true;
        }
    }
}

// The apply hook may assign one of the block's settings, as a command it takes back or a value it rounds to what its
// device has. A host reads and saves the assigned value, and the next apply's `old` holds it. An assigned value meets the
// key's limits, as a caller's does; one outside them is a failure of the hook.
void SettingsBase::findAssigned(AppliedBatch& batch) {
    for (const auto& [key, now] : readFields(false)) {
        const Declaration* declaration = _table.find(key);
        if (declaration == nullptr || declaration->source != DeclarationSource::reflected || declaration->isFixed()) {
            continue;
        }
        const pmt::Value* beforeHook = nullptr; // a key the batch wrote holds the value it wrote, any other its value before
        if (const auto wrote = batch.changedValues.find(key); wrote != batch.changedValues.end()) {
            beforeHook = &wrote->second;
        } else if (const auto old = batch.before.find(key); old != batch.before.end()) {
            beforeHook = &old->second;
        }
        if (beforeHook == nullptr || sameValue(*beforeHook, now)) {
            continue;
        }
        batch.assigned.insert(key);
        if (std::optional<std::string> refusal = refuseByLimits(*declaration, now); refusal && !batch.thrown) {
            batch.hookFailures.try_emplace(key, std::format("{} (assigned by the block)", *refusal));
        }
    }
}

// the hook is not run again, so a failure in it takes back every key the batch changed and every setting it assigned: a
// key kept in force could break a rule it holds with a key taken back. The key the block failed or assigned keeps its
// reason and each other key names it
void SettingsBase::takeBackFailures(AppliedBatch& batch) {
    if (batch.thrown || !batch.hookFailures.empty()) {
        for (const auto& [changedKey, _] : batch.changedValues) {
            const std::string key(changedKey);
            batch.takenBack.insert(key);
            if (batch.thrown) {
                batch.failed.insert_or_assign(key, *batch.thrown);
            } else if (const auto own = batch.hookFailures.find(key); own != batch.hookFailures.end()) {
                batch.failed.insert_or_assign(key, own->second);
            } else {
                const auto& [named, reason] = *batch.hookFailures.begin();
                batch.failed.insert_or_assign(key, std::format("{}: {}", named, reason));
                batch.namesOther.insert(key);
            }
        }
        batch.takenBack.merge(batch.assigned);
        batch.assigned.clear();
    } else if (!batch.verdict) {
        // a member that refused a key took none of the keys of its call, and each comes back failed; the merged block
        // takes them back, and a member that took them keeps them
        const auto failKey = [&batch](const std::string& key, const std::string& reason) {
            batch.failed.insert_or_assign(key, reason);
            batch.takenBack.insert(key);
        };
        for (const Rejection& entry : batch.verdict.error()) {
            if (entry.key.empty()) {
                for (const auto& [key, _] : batch.changedValues) {
                    failKey(std::string(key), entry.reason);
                }
            } else if (batch.written.contains(entry.key)) {
                failKey(entry.key, entry.reason);
            }
        }
    }
    for (const std::string& key : batch.takenBack) {
        const Declaration* declaration = _table.find(key);
        if (declaration == nullptr) {
            continue;
        }
        if (const auto old = batch.oldFields.find(key); old != batch.oldFields.end()) {
            std::ignore = writeField(*declaration, old->second);
            // a hook that resized a port collection and then failed leaves the size it gave, so the collection takes the
            // size of the restored count
            for (const std::string& collection : declaration->portCollections) {
                const auto          resize = _table.collectionResizes.find(collection);
                const std::uint64_t count  = settings::detail::losslessAs<std::uint64_t>(old->second).value_or(0U);
                if (resize != _table.collectionResizes.end() && std::in_range<std::size_t>(count)) {
                    resize->second(_block, static_cast<std::size_t>(count));
                }
            }
        }
    }
}

// each failure with its batch, the record of each key given that did not fail, and the level in force
void SettingsBase::recordBatch(const AppliedBatch& batch) {
    for (const auto& [key, reason] : batch.failed) {
        _failures.insert_or_assign(key, settings::detail::Failure{.batch = batch.number, .reason = reason});
        if (batch.reports(key)) {
            notify(NotificationLevel::error, NotificationKind::failed, key, reason);
        }
    }
    // a failed key keeps the record it held before the batch
    for (const auto& [key, change] : batch.taken.keys) {
        if (!batch.failed.contains(key) && change.given) {
            _record.insert_or_assign(key, change.value);
        }
    }
    for (const std::string& key : batch.assigned) {
        if (const auto record = _record.find(key); record != _record.end()) {
            if (const auto now = _inForce.find(key); now != _inForce.end()) {
                record->second = now->second;
            }
        }
    }
    const auto level = _inForce.find(kNotificationLevelKey);
    const auto named = level != _inForce.end() ? parseNotificationLevel(level->second.value_or(std::string_view{})) : std::nullopt;
    _ownLevel.store(named ? static_cast<std::uint8_t>(*named) : kNoLevel, std::memory_order_relaxed);
}

void SettingsBase::notifyChanges(const AppliedBatch& batch) const {
    KeySet keys = batch.assigned; // a key the hook assigned is a change even where the call did not send it
    for (const auto& entry : batch.taken.keys) {
        keys.insert(entry.first);
    }
    for (const std::string& key : keys) {
        if (batch.failed.contains(key)) {
            continue;
        }
        const std::optional<pmt::Value> now    = heldValue(key);
        const auto                      old    = batch.before.find(key);
        const bool                      byHook = batch.assigned.contains(key);
        // a key the batch did not change and whose read the hook did not move is no change a watcher follows. A key the hook
        // assigned is announced only where it differs from its value before the batch, as the caller's change
        if ((byHook || !batch.changedValues.contains(key)) && old != batch.before.end() && now && sameValue(old->second, *now)) {
            continue;
        }
        notify(NotificationLevel::info, NotificationKind::changed, key, "applied");
    }
}

std::optional<std::string> SettingsBase::failedReason(std::string_view key, std::uint64_t batch, const pmt::Value& sent) const {
    const auto failure = _failures.find(key);
    if (failure == _failures.end()) {
        return std::nullopt;
    }
    if (failure->second.batch == batch) {
        return failure->second.reason;
    }
    // a later batch's failure replaced this one's; the key did not take when the value a read returns is not the one sent
    const std::optional<pmt::Value> now = heldValue(key);
    if (failure->second.batch > batch && (!now || !sameValue(*now, sent))) {
        return failure->second.reason;
    }
    return std::nullopt;
}

Values SettingsBase::resultOf(std::uint64_t batch, const ValueMap& sent) const {
    const std::string_view pendingCause = _state != BlockState::running ? kPendingNotRunning : kPendingTimeout;
    Values                 values;
    for (const auto& [key, value] : sent) {
        if (std::optional<std::string> reason = failedReason(key, batch, value); reason) {
            values.insert_or_assign(key, Value{.state = Value::State::failed, .value = {}, .reason = std::move(*reason)});
        } else if (_appliedBatch < batch) {
            values.insert_or_assign(key, Value{.state = Value::State::pending, .value = {}, .reason = std::string(pendingCause)});
        } else if (const std::optional<pmt::Value> now = heldValue(key); !now || !sameValue(*now, value)) {
            values.insert_or_assign(key, Value{.state = Value::State::value, .value = now.value_or(pmt::Value{}), .reason = {}});
        }
    }
    return values;
}

bool SettingsBase::waitsForApply(Timeout timeout) const {
    return !(timeout && *timeout <= noWait) && scheduler::activeSchedulerWorker() == nullptr; // a worker waits for no apply, since the apply may need it
}

std::optional<Clock::time_point> SettingsBase::applyDeadline(Clock::time_point calledAt, Timeout timeout) const {
    const SchedulerLink*            link   = _schedulerLink.load(std::memory_order_acquire);
    const std::chrono::milliseconds wanted = timeout && *timeout > noWait ? *timeout : (link != nullptr ? link->defaultTimeout() : kDefaultTimeout);
    // `calledAt + wanted` would overflow the clock, so a timeout past the clock's range waits with no deadline
    if (wanted >= std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - calledAt)) {
        return std::nullopt;
    }
    return calledAt + wanted;
}

Values SettingsBase::awaitBatch(Lock& lock, const Merged& merged, std::optional<Clock::time_point> deadline) {
    const auto settled = [this, &merged] { return _appliedBatch >= merged.batch || _state != merged.stateNoted; };
    if (!deadline) {
        _settled.wait(lock, settled);
    } else if (!_settled.wait_until(lock, *deadline, settled) && _state != BlockState::running) {
        return pendingFor(merged.sent, kPendingTimeout); // the apply under way on another thread takes the batch after its hook
    }
    return resultOf(merged.batch, merged.sent);
}

Values SettingsBase::finish(const Merged& merged, Clock::time_point calledAt, Timeout timeout) {
    const bool waits = waitsForApply(timeout);
    if (std::optional<Lock> lock = applyAtCall(merged); lock) {
        if (_appliedBatch >= merged.batch) {
            return resultOf(merged.batch, merged.sent);
        }
        // the apply under way takes the batch when its hook returns; a hook's own call does not wait for the apply it runs in
        return waits && !appliesHere() ? awaitBatch(*lock, merged, applyDeadline(calledAt, timeout)) : pendingFor(merged.sent, kPendingQueued);
    }
    if (_table.isScheduler && merged.stateNoted == BlockState::running) { // no apply comes before the next start
        return pendingFor(merged.sent, kPendingNextStart);
    }
    if (merged.waking && merged.schedulerLink != nullptr) {
        merged.schedulerLink->wake();
    }
    if (waits && merged.stateNoted == BlockState::running && !merged.sent.empty()) {
        Lock lock(_lock);
        return awaitBatch(lock, merged, applyDeadline(calledAt, timeout));
    }
    const std::string_view cause = merged.stateNoted != BlockState::running ? kPendingNotRunning : (waits ? kPendingTimeout : kPendingOnWorker);
    return pendingFor(merged.sent, cause);
}

std::expected<Values, Rejected> SettingsBase::set(const property_map& changes, Timeout timeout) {
    const Clock::time_point calledAt = Clock::now();
    if (std::expected<void, Rejected> used = ready(); !used) {
        if (std::optional<std::expected<Values, Rejected>> judged = setUpByCall(changes, true); judged) {
            return std::move(*judged);
        }
    }
    if (_composite != nullptr && _composite->namesParameter(changes)) { // the composite lock comes before the block lock
        return _composite->set(*this, changes, calledAt, timeout);
    }
    std::expected<Merged, Rejected> merged = checkAndMerge(changes, nullptr, false);
    if (!merged) {
        return std::unexpected(std::move(merged.error()));
    }
    return finish(*merged, calledAt, timeout);
}

void SettingsBase::notifyRefused(const Rejected& refused) const {
    for (const Rejection& entry : refused) {
        notify(NotificationLevel::error, NotificationKind::failed, entry.key, entry.reason);
    }
}

std::expected<Values, Rejected> SettingsBase::set(std::string_view key, pmt::Value value, Timeout timeout) { return set(property_map{{std::pmr::string(key), std::move(value)}}, timeout); }

std::optional<std::expected<Values, Rejected>> SettingsBase::setUpByCall(const property_map& changes, bool store) {
    Lock lock(_lock); // the setup and its answer in one hold, released only while the apply hook runs
    if (appliesHere()) {
        return std::unexpected(Rejected{invalidEntry({}, kFromOwnHook)});
    }
    awaitApply(lock);
    if (_setUp) {
        return std::nullopt;
    }
    SetUpVerdict verdict = setUpWith(lock, changes, store);
    if (!verdict.entries.empty()) {
        return std::unexpected(std::move(verdict.entries));
    }
    ValueMap sent;
    for (const auto& [key, _] : changes) {
        if (const auto it = verdict.merged.sent.find(std::string_view(key)); it != verdict.merged.sent.end()) {
            sent.insert(*it);
        }
    }
    return resultOf(verdict.merged.batch, sent);
}

std::expected<void, Rejected> SettingsBase::check(const property_map& changes) {
    if (std::expected<void, Rejected> used = ready(); !used) {
        if (std::optional<std::expected<Values, Rejected>> judged = setUpByCall(changes, false); judged) {
            const auto givenByCall     = [&](const Rejection& entry) { return std::ranges::any_of(changes, [&](const auto& change) { return std::string_view(change.first) == entry.key; }); };
            const bool replacesRefused = std::ranges::any_of(used.error(), givenByCall);
            // a setup the apply hook refused stays refused: unless the call gives a key that refusal names, the earlier
            // refusal is the answer, though the call's values pass
            if (judged->has_value() && !heldNotReady() && !replacesRefused) {
                return std::unexpected(std::move(used.error()));
            }
            return judged->transform([](const Values&) {});
        }
    }
    if (_composite != nullptr && _composite->namesParameter(changes)) { // the composite lock comes before the block lock
        return _composite->check(*this, changes);
    }
    const std::lock_guard lock(_lock);
    return checkChanges(changes).transform([](const CheckedCall&) {});
}

std::expected<Value, Rejected> SettingsBase::get(std::string_view key) const {
    const std::array<std::string, 1UZ> keys{std::string(key)};
    return get(std::span<const std::string>(keys)).transform([](Values values) { return std::move(values.begin()->second); });
}

std::expected<Values, Rejected> SettingsBase::get(std::span<const std::string> keys) const {
    if (_composite == nullptr) {
        return readOwn(keys);
    }
    std::vector<std::string> ownKeys;
    std::ranges::copy_if(keys, std::back_inserter(ownKeys), [this](const std::string& key) { return !_composite->declares(key); });
    Values parameters = _composite->readParameters(keys); // the composite lock is released before the block lock is taken
    if (!keys.empty() && ownKeys.empty()) {
        return parameters;
    }
    std::expected<Values, Rejected> own = readOwn(ownKeys);
    if (own) {
        own->merge(parameters);
    }
    return own;
}

// the value of each key that holds one, over the values in force: a read-only setting's field, then the `Status` value
// the block published by key or core copied, with its reason, then a value that waits for the block's start or resume,
// as sent
Values SettingsBase::readValues() const {
    Values     values;
    const auto held = [this, &values](const std::string& key, pmt::Value value) {
        const auto published = _published.find(key);
        values.insert_or_assign(key, Value{.state = Value::State::value, .value = std::move(value), .reason = published != _published.end() ? published->second.reason : std::string{}});
    };
    if (!_setUp) {
        for (auto& [key, value] : sourceBeforeInit()) {
            held(key, std::move(value));
        }
        return values;
    }
    for (const auto& [key, value] : _inForce) {
        held(key, value);
    }
    for (auto& [key, value] : readFields(true)) {
        held(key, std::move(value));
    }
    for (const auto& [key, published] : _published) {
        held(key, published.value);
    }
    if (_state != BlockState::running) {
        const auto waiting = [&values](const PendingChanges& changes) {
            for (const auto& [key, change] : changes.keys) {
                values.insert_or_assign(key, Value{.state = Value::State::value, .value = change.value, .reason = {}});
            }
        };
        if (_applying) {
            waiting(*_applying);
        }
        waiting(_pending);
    }
    return values;
}

std::expected<Values, Rejected> SettingsBase::readOwn(std::span<const std::string> keys) const {
    // a read returns the values in force while an apply hook runs on another thread, and waits for a setup under way
    // there, whose hook writes the fields a read before the setup reads
    Lock lock(_lock);
    if (!_setUp && !appliesHere()) {
        awaitApply(lock);
    }
    Values source = readValues();
    // a host that reads a status value has the next work call copy the block's `Status`
    const auto wantStatus = [this] { _statusWanted.store(true, std::memory_order_relaxed); };
    if (keys.empty()) {
        if (std::ranges::any_of(_table.keys, [](const auto& entry) { return entry.second.isReported(); })) {
            wantStatus();
        }
        return source;
    }
    Values   values;
    Rejected rejected;
    for (const std::string& asked : keys) {
        const Declaration* declaration = _table.find(asked);
        if (declaration == nullptr) {
            rejected.push_back(invalidEntry(asked, kUndeclared));
            continue;
        }
        if (declaration->isReported()) {
            wantStatus();
        }
        const auto found = source.find(asked);
        if (found == source.end()) {
            const bool applying = _applying && _applying->keys.contains(asked);
            if (applying || (_pending.keys.contains(asked) && _state == BlockState::running)) { // a read waits for nothing, so it gives no cause
                values.insert_or_assign(asked, Value{.state = Value::State::pending, .value = {}, .reason = {}});
            } else {
                rejected.push_back(invalidEntry(asked, kNoValue));
            }
            continue;
        }
        values.insert_or_assign(asked, std::move(found->second));
    }
    if (!rejected.empty()) {
        return std::unexpected(std::move(rejected));
    }
    return values;
}

std::expected<Values, Rejected> SettingsBase::resetDefaults(Timeout timeout) {
    const Clock::time_point calledAt = Clock::now();
    if (std::expected<void, Rejected> used = ready(); !used) {
        return std::unexpected(std::move(used.error()));
    }
    std::expected<Merged, Rejected> merged;
    {
        const std::lock_guard lock(_lock);
        property_map          defaults;
        for (const auto& [key, value] : _storedDefaults) {
            defaults.insert_or_assign(std::pmr::string(key), value);
        }
        merged = checkAndMergeHeld(defaults, nullptr, true);
    }
    if (!merged) {
        return std::unexpected(std::move(merged.error()));
    }
    return finish(*merged, calledAt, timeout);
}

// the work call waits for no lock: a change it finds while another thread holds the lock, or while an apply is under way
// there, applies at its next work call, or with that apply
std::optional<Rejected> SettingsBase::applyWhenDue(bool inWork, property_map* forwarded) {
    const auto withForwards = [this, forwarded](Rejected failed) {
        if (forwarded != nullptr) {
            *forwarded = std::exchange(_toForward, property_map{});
        }
        return failed;
    };
    Lock lock(_lock, std::try_to_lock);
    if (!lock.owns_lock() || _applying != nullptr) {
        return std::nullopt;
    }
    if (inWork && _graphLink != nullptr && _state != BlockState::running) { // a graph's block applies on its worker only while it runs
        return std::nullopt;
    }
    if (!_notReady.empty()) { // a block that is not ready applies nothing until a `set` makes it ready
        return withForwards(_notReady);
    }
    if (_graphLink == nullptr && !_setUp) {
        lock.unlock();
        if (std::expected<void, Rejected> used = ready(); !used) {
            return std::move(used.error());
        }
        lock.lock();
        if (_applying != nullptr) {
            return std::nullopt;
        }
    }
    // a work call applies one batch: a change merged during its hook is the next work call's, so a host's sets hold up
    // neither this call nor a stop waiting for it
    return withForwards(apply(lock, !inWork));
}

std::optional<property_map> SettingsBase::applyInWork() {
    property_map forwarded;
    return applyWhenDue(true, &forwarded).transform([&forwarded](const Rejected&) { return std::move(forwarded); });
}

Rejected SettingsBase::tagEnters(const property_map& coupled, bool resetDefaults) {
    property_map          changes;
    KeySet                tagSets;
    const std::lock_guard lock(_lock); // the filter below, the check and the merge in one hold
    {
        for (const auto& [key, sent] : coupled) {
            const Declaration* declaration = _table.find(key);
            if (declaration == nullptr) {
                changes.insert_or_assign(key, sent);
                continue;
            }
            tagSets.emplace(key);
            std::expected<pmt::Value, std::string> converted = convert(*declaration, sent);
            if (!converted) { // the check refuses the value as sent
                changes.insert_or_assign(key, sent);
                continue;
            }
            // a relay republishes every tag it receives, so a tag at the value in force changes nothing unless it replaces a pending value
            if (!_pending.keys.contains(std::string_view(key)) && holdsInForce(key, *converted)) {
                continue;
            }
            changes.insert_or_assign(key, std::move(*converted));
        }
        if (resetDefaults) {
            for (const auto& [key, value] : _storedDefaults) {
                changes.try_emplace(std::pmr::string(key), value);
            }
        }
    }
    if (!changes.empty() || resetDefaults) {
        if (std::expected<Merged, Rejected> merged = checkAndMergeHeld(changes, &tagSets, resetDefaults); !merged) {
            for (const Rejection& entry : merged.error()) {
                notify(NotificationLevel::error, NotificationKind::failed, entry.key, std::format("tag value refused: {}", entry.reason));
            }
            return std::move(merged.error());
        }
    }
    return {};
}

void SettingsBase::forwardTag(std::string_view tagKey, pmt::Value value) {
    assert(_hookBatch != nullptr && "a block forwards a tag from its settings hook");
    if (_hookBatch != nullptr) {
        _hookBatch->forwards.insert_or_assign(std::pmr::string(tagKey), std::move(value));
    }
}

void SettingsBase::publish(std::string_view key, pmt::Value value, std::string_view reason) {
    const Declaration*    declaration = _table.find(key);
    const std::lock_guard lock(_lock);
    if (inApplyHook()) {
        notify(NotificationLevel::error, NotificationKind::failed, key, kPublishInApply);
        return;
    }
    if (declaration == nullptr || !declaration->isReported()) {
        notify(NotificationLevel::error, NotificationKind::failed, key, declaration == nullptr ? kUndeclared : kPublishSetting);
        return;
    }
    if (!holdsDeclaredType(*declaration, value)) {
        std::expected<pmt::Value, std::string> typed = convert(*declaration, value);
        if (!typed) { // the field cannot hold the value, so a read keeps what it returned
            notify(NotificationLevel::error, NotificationKind::failed, key, typed.error());
            return;
        }
        value = std::move(*typed);
    }
    // a read returns this value, as it returns a copy of the block's `Status`
    assignAt(_published, key, settings::detail::PublishedValue{.value = std::move(value), .reason = std::string(reason)});
    notify(NotificationLevel::info, NotificationKind::changed, key, reason.empty() ? std::string_view("the block published the value") : reason);
    if (SchedulerLink* link = _schedulerLink.load(std::memory_order_acquire); link != nullptr) {
        link->wake();
    }
}

// the flag falls before the block's members are read: a host's read during the copy raises it again for the next work
// call. In the block's base destructor the block's own members, its `Status` among them, are already
// destroyed
void SettingsBase::copyStatus() {
    if (_fieldsEnded) {
        return;
    }
    _statusWanted.store(passes(NotificationLevel::info), std::memory_order_relaxed);
    if (const std::vector<StatusValue> values = changedStatus(); !values.empty()) {
        const std::lock_guard lock(_lock);
        storeStatus(values);
    }
}

// the flag stays raised while another thread holds the lock, so the next work call copies
void SettingsBase::copyStatusInWork() {
    const Lock lock(_lock, std::try_to_lock);
    if (!lock.owns_lock() || _fieldsEnded) {
        return;
    }
    _statusWanted.store(passes(NotificationLevel::info), std::memory_order_relaxed);
    storeStatus(changedStatus());
}

void SettingsBase::storeStatus(std::span<const StatusValue> values) {
    for (const StatusValue& entry : values) {
        const auto published = _published.find(entry.key);
        if (published != _published.end() && sameValue(published->second.value, entry.value)) {
            continue;
        }
        const bool replaces = published != _published.end(); // the first copy is no change a watcher follows
        assignAt(_published, entry.key, settings::detail::PublishedValue{.value = entry.value});
        if (replaces) {
            notify(NotificationLevel::info, NotificationKind::changed, entry.key, "the block reported the value");
        }
    }
}

void SettingsBase::fail(std::string_view key, std::string_view reason) {
    const std::lock_guard lock(_lock);
    if (inApplyHook()) { // the apply decides what a failure in its hook takes back; another thread's fails the key later
        _hookBatch->hookFailures.insert_or_assign(std::string(key), std::string(reason));
    } else if (_state == BlockState::starting) {
        failAtStart(key, reason);
    } else {
        failOutsideHook(key, reason);
    }
}

void SettingsBase::failOutsideHook(std::string_view key, std::string_view reason) {
    _failures.insert_or_assign(std::string(key), settings::detail::Failure{.batch = _applyingBatch, .reason = std::string(reason)});
    if (const auto it = _published.find(key); it != _published.end()) {
        _published.erase(it);
    }
    notify(NotificationLevel::error, NotificationKind::failed, key, reason);
    if (SchedulerLink* link = _schedulerLink.load(std::memory_order_acquire); link != nullptr) {
        link->wake();
    }
}

// a key the device lacks leaves in force
void SettingsBase::failAtStart(std::string_view key, std::string_view reason) {
    _failures.insert_or_assign(std::string(key), settings::detail::Failure{.batch = _runBatch, .reason = std::string(reason)});
    if (const auto record = _record.find(key); record != _record.end()) {
        _record.erase(record);
    }
    assignAt(_runKeys, key, pmt::Value{});
    if (const auto inForce = _inForce.find(key); inForce != _inForce.end()) {
        _inForce.erase(inForce);
    }
    notify(NotificationLevel::error, NotificationKind::failed, key, reason);
}

Rejected SettingsBase::beginRun(bool isStart) {
    Lock lock(_lock);
    awaitApply(lock); // an apply at the call on another thread, of a port key, ends before the start
    if (!_notReady.empty()) {
        return _notReady;
    }
    _runKeys.clear();
    _runBatch = 0U;
    if (isStart) { // the start hook opens the device again, so the previous run's marks end here
        std::erase_if(_failures, [this](const auto& entry) { return !_inForce.contains(entry.first); });
        _state = BlockState::starting;
    }
    for (const auto& [key, change] : _pending.keys) {
        _runKeys.insert_or_assign(key, change.value);
    }
    const bool pendingAny = !_pending.empty();
    if (pendingAny) {
        _runBatch = _nextBatch;
    } else if (isStart) { // a start has a batch of its own, which a failure of the start hook carries
        _runBatch      = _nextBatch++;
        _applyingBatch = _runBatch;
        _appliedBatch  = std::max(_appliedBatch, _runBatch);
    }
    if (passes(NotificationLevel::info)) { // a watcher follows the block's `Status`: each work call of the run copies it
        _statusWanted.store(true, std::memory_order_relaxed);
    }
    if (pendingAny) {
        std::ignore = apply(lock); // the outcome reads each failure
    }
    return {};
}

Values SettingsBase::runOutcome() const {
    const std::lock_guard lock(_lock);
    Values                values;
    for (const auto& [key, sent] : _runKeys) {
        if (std::optional<std::string> reason = failedReason(key, _runBatch, sent); reason) {
            values.insert_or_assign(key, Value{.state = Value::State::failed, .value = {}, .reason = std::move(*reason)});
        } else if (_appliedBatch < _runBatch) {
            values.insert_or_assign(key, Value{.state = Value::State::pending, .value = {}, .reason = std::string(kPendingTimeout)});
        }
    }
    return values;
}

void SettingsBase::moveState(BlockState state) {
    Lock       lock(_lock);
    const bool stops = state == BlockState::stopped && (_state == BlockState::running || _state == BlockState::paused);
    // a stop on another thread waits for the apply under way, whose hook writes the fields read below; a hook that stops
    // its own block runs on the applying thread and does not wait for itself
    if (stops && !appliesHere()) {
        awaitApply(lock);
    }
    if (stops && !_fieldsEnded) {
        restoreWritableFields(readFields(false));
    }
    _state = state;
    _settled.notify_all();
}

void SettingsBase::endFields() {
    const std::lock_guard lock(_lock);
    _fieldsEnded = true;
}

void SettingsBase::attachGraph(GraphLink* link) {
    const std::lock_guard lock(_lock);
    _graphLink = link;
}

void SettingsBase::detachGraph(const GraphLink* link) {
    const std::lock_guard lock(_lock);
    if (_graphLink == link) {
        _graphLink = nullptr;
    }
}

void SettingsBase::attachScheduler(SchedulerLink* link) { _schedulerLink.store(link, std::memory_order_release); }

void SettingsBase::detachScheduler(SchedulerLink* link) {
    SchedulerLink* attached = link;
    _schedulerLink.compare_exchange_strong(attached, nullptr, std::memory_order_acq_rel);
}

property_map SettingsBase::savedValues() const {
    property_map          values = _composite != nullptr ? _composite->record() : property_map{}; // the composite lock is released before the block lock is taken
    const std::lock_guard lock(_lock);
    if (!_setUp) {
        for (const auto& [key, sent] : _constructedWith) {
            if (const Declaration* declaration = _table.find(key); declaration != nullptr && !declaration->isReadOnly()) {
                values.insert_or_assign(key, sent);
            }
        }
        return values;
    }
    for (const auto& [key, value] : _record) {
        values.insert_or_assign(std::pmr::string(key), value);
    }
    const auto overlay = [&values](const PendingChanges& changes) {
        for (const auto& [key, change] : changes.keys) {
            if (change.given) {
                values.insert_or_assign(std::pmr::string(key), change.value);
            }
        }
    };
    if (_applying) {
        overlay(*_applying);
    }
    overlay(_pending);
    return values;
}

bool SettingsBase::isGiven(std::string_view key) const {
    if (_composite != nullptr && _composite->declares(key) && _composite->record().contains(key)) { // the composite lock is released before the block lock is taken
        return true;
    }
    const auto givenIn = [key](const PendingChanges& changes) {
        const auto it = changes.keys.find(key);
        return it != changes.keys.end() && it->second.given;
    };
    const std::lock_guard lock(_lock);
    if (!_setUp) { // a set() that sets the block up gives its keys in the batch the setup's hook runs
        const Declaration* declaration = _table.find(key);
        const bool         writable    = declaration != nullptr && !declaration->isReadOnly();
        return (writable && _constructedWith.contains(key)) || (_applying != nullptr && givenIn(*_applying));
    }
    return _record.contains(key) || (_applying != nullptr && givenIn(*_applying)) || givenIn(_pending);
}

std::set<std::string> SettingsBase::writableMembers() const {
    std::set<std::string> names;
    if (_composite != nullptr) {
        std::ranges::copy(_composite->parameterNames(), std::inserter(names, names.end()));
    }
    for (const auto& [name, declaration] : _table.keys) {
        if (!declaration.isReadOnly()) {
            names.insert(name);
        }
    }
    return names;
}

void SettingsBase::describe() {
    const std::lock_guard lock(_lock);
    describeBlock();
}

namespace {
// why `key` cannot be a coupling's tag key, or nothing for a key that can
[[nodiscard]] std::optional<std::string_view> refuseTagKey(std::string_view key) {
    const bool printable = std::ranges::all_of(key, [](char c) { return static_cast<unsigned char>(c) > 0x20U && c != 0x7F; });
    if (key.starts_with(':') || gr::tag::nameOf(key).empty() || !printable) {
        return "not domain:name without spaces";
    }
    if (std::ranges::contains(gr::tag::kControlKeys, key)) {
        return "reserved by the framework";
    }
    return std::nullopt;
}
} // namespace

std::expected<void, Rejected> SettingsBase::setTagCouplings(const property_map& couplings) {
    Rejected                                        refused;
    std::map<std::string, std::string, std::less<>> changes;    // an empty tag key removes the coupling
    std::map<std::string, std::string, std::less<>> parameters; // a recipe composite's, which it keeps
    for (const auto& [setting, key] : couplings) {
        const Declaration* declaration = _table.find(setting);
        const bool         isParameter = declaration == nullptr && _composite != nullptr && _composite->declares(setting); // a tag that enters the composite sets it
        if (!isParameter && (declaration == nullptr || declaration->isReadOnly())) {
            refused.push_back(invalidEntry(std::string(setting), declaration != nullptr && declaration->isReported() ? kStatus : "not writable"));
            continue;
        }
        const std::string      settingKey(setting);
        const std::string_view spelled = key.value_or(std::string_view{});
        if (spelled.data() == nullptr) {
            refused.push_back(invalidEntry(settingKey, std::format("tag key not a text: {}", key)));
            continue;
        }
        const std::string_view canonical = gr::tag::canonicalKey(spelled);
        if (!spelled.empty()) { // an empty key removes the coupling; a lone colon is a malformed key
            if (const std::optional<std::string_view> reason = refuseTagKey(canonical)) {
                refused.push_back(invalidEntry(settingKey, std::format("tag key {}: {}", spelled, *reason)));
                continue;
            }
        }
        (isParameter ? parameters : changes).insert_or_assign(settingKey, std::string(canonical));
    }
    if (!refused.empty()) {
        return std::unexpected(std::move(refused));
    }
    for (auto& [parameter, key] : parameters) {
        _composite->couple(parameter, std::move(key));
    }
    const std::lock_guard lock(_lock);
    for (auto& [setting, key] : changes) {
        if (key.empty()) {
            _couplings.erase(setting);
        } else {
            _couplings.insert_or_assign(setting, std::move(key));
        }
    }
    refreshReadsTags();
    return {};
}

property_map SettingsBase::tagCouplings() const {
    property_map          table = _composite != nullptr ? _composite->couplings() : property_map{}; // the composite lock is released before the block lock is taken
    const std::lock_guard lock(_lock);
    for (const auto& [setting, key] : _couplings) {
        table.insert_or_assign(std::pmr::string(setting), pmt::Value(key));
    }
    return table;
}

Rejected SettingsBase::tagEnters(const property_map& tagMap) {
    // the tag's own comparison takes each spelling of its key
    const bool resetDefaults = std::ranges::any_of(tagMap, [](const auto& entry) { return entry.first == gr::tag::RESET_DEFAULTS; });
    // a block that follows no tag key takes no lock here
    if (!_readsTags.load(std::memory_order_acquire) && !resetDefaults) {
        return {};
    }
    // the composite translates a tag where its input enters, before this block reads its own couplings
    settings::detail::CompositeSettings* const entered    = _compositeEntry.load();
    const property_map                         translated = entered != nullptr ? entered->translateTag(*this, tagMap) : property_map{};
    property_map                               coupled;
    {
        // a tag's values have no place to wait for a later work call, so the work call that reads the tag waits for the lock
        const std::lock_guard lock(_lock);
        // a tag at the value in force changes nothing unless it replaces a pending value, so it allocates nothing; every
        // key of a tag that resets the defaults takes the check below, where the key the tag carries decides whether its
        // default is given
        const auto restatesInForce = [this, resetDefaults](std::string_view setting, const pmt::Value& sent) {
            const Declaration* declaration = _table.find(setting);
            if (resetDefaults || declaration == nullptr || _pending.keys.contains(setting)) {
                return false;
            }
            const std::expected<pmt::Value, std::string> converted = convert(*declaration, sent);
            return converted.has_value() && holdsInForce(setting, *converted);
        };
        for (const auto& [setting, key] : _couplings) {
            if (const auto tagged = tagMap.find(std::string_view(key)); tagged != tagMap.end() && !restatesInForce(setting, tagged->second)) {
                coupled.insert_or_assign(std::pmr::string(setting), tagged->second);
            }
        }
        for (const auto& [innerKey, setting] : _innerTagKeys) {
            if (const auto tagged = tagMap.find(std::string_view(innerKey)); tagged != tagMap.end()) {
                coupled.insert_or_assign(std::pmr::string(setting), tagged->second);
            } else if (const auto own = translated.find(std::string_view(innerKey)); own != translated.end()) {
                coupled.insert_or_assign(std::pmr::string(setting), own->second);
            }
        }
        for (const auto& [innerKey, value] : translated) { // the inner tag keys follow the stream to the inner blocks after this one
            _toForward.insert_or_assign(innerKey, value);
        }
        if (!translated.empty()) { // the next apply forwards them at the tag's sample, though this block sets nothing
            _hasWork.store(true, std::memory_order_release);
        }
    }
    if (coupled.empty() && !resetDefaults) {
        return {};
    }
    return tagEnters(coupled, resetDefaults);
}

} // namespace gr
