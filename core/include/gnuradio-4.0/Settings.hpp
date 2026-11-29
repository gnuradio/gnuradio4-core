#ifndef GNURADIO_SETTINGS_HPP
#define GNURADIO_SETTINGS_HPP

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gnuradio-4.0/SettingDeclaration.hpp>
#include <gnuradio-4.0/SettingNotification.hpp>
#include <gnuradio-4.0/SettingValue.hpp>
#include <gnuradio-4.0/SharedState.hpp>
#include <gnuradio-4.0/Tag.hpp>
#include <gnuradio-4.0/Value.hpp>

namespace gr {
struct SettingsBase;
} // namespace gr

namespace gr::settings {

// the prefix of the tag keys a recipe composite adds to a tag that enters it, one per inner setting a parameter
// drives; the composite's unique name follows it, and an output port that leaves that composite drops them
inline constexpr std::string_view kInnerTagKeyPrefix = "gr:composite:";

using ValueMap = std::map<std::string, pmt::Value, std::less<>>;
using KeySet   = std::set<std::string, std::less<>>;

template<typename TBlock>
struct BlockSettingsOf;

namespace detail {

struct CompositeSettings;

// the graph that holds a block, as its settings see it
struct GraphLink {
    virtual ~GraphLink() = default;
    // the name of a port of `collection` the graph's wrapper exports, else of the first port at or past `count` that an
    // edge holds, or nothing
    [[nodiscard]] virtual std::optional<std::string> edgeAtOrPast(std::string_view collection, std::size_t count) const = 0;
    // rebuilds what the graph derives from the block's ports after a port key resized a collection
    virtual void refreshPorts() = 0;
};

// the scheduler that holds a block's graph, as its settings see it; a block no scheduler holds has none
struct SchedulerLink {
    virtual ~SchedulerLink() = default;
    // wakes the idle workers, unless the scheduler neither runs nor starts or this thread is one of its workers
    virtual void wake() = 0;
    // holds a notification for the scheduler's next delivery
    virtual void push(Notification notification) = 0;
    // the level of the nearest scheduler up that has one of its own, read at each notification
    [[nodiscard]] virtual std::optional<NotificationLevel> level() const = 0;
    // the wait of a call that names no timeout
    [[nodiscard]] virtual std::chrono::milliseconds defaultTimeout() const = 0;
    // delivers what the scheduler holds, for a scheduler nested in it that does not run and whose delivery no
    // message pass of its parent would carry on
    virtual void deliver() {}
};

// `starting` from the first step of a start to its last
enum class BlockState : std::uint8_t { stopped, starting, running, paused, error };

struct PendingChange {
    pmt::Value value{};
    bool       given = false; // a caller sent the key; a tag gives none of the keys it sets
};

struct PendingChanges {
    std::map<std::string, PendingChange, std::less<>> keys{};
    bool                                              reset   = false;
    bool                                              recheck = false; // a call was checked against a batch whose apply may not keep its values

    [[nodiscard]] bool empty() const noexcept { return keys.empty() && !reset; }
};

// a value of the block's `Status` as a read returns it: one the block published by key, with its reason, or a copy
struct PublishedValue {
    pmt::Value  value{};
    std::string reason{};
};

struct Merged {
    ValueMap       sent{};
    std::uint64_t  batch         = 0U;
    GraphLink*     graphLink     = nullptr;
    SchedulerLink* schedulerLink = nullptr;
    BlockState     stateNoted    = BlockState::stopped;
    bool           waking        = false;
    bool           changesPorts  = false;
};

struct CheckedCall {
    ValueMap   converted{};
    KeySet     given{};
    bool       changesPorts = false;
    BlockState stateNoted   = BlockState::stopped;
};

struct Failure {
    std::uint64_t batch = 0U;
    std::string   reason{};
};

// a judgment of the block's setup; no entries when its settings passed
struct SetUpVerdict {
    Rejected entries{};
    bool     notReady = false; // the entries hold the block not ready; else they refuse the values given to it
    Merged   merged{};
};

// the key whose field in the block lies at `field`, or none
[[nodiscard]] std::optional<std::string_view> keyOfField(const DeclarationTable& table, void* block, const void* field);

// a hook names a key by a setting member of its block; a string that is no member names the key by its text
template<typename TName>
[[nodiscard]] std::string_view keyNamed(const DeclarationTable& table, void* block, const TName& name) {
    const std::optional<std::string_view> key = keyOfField(table, block, std::addressof(name));
    if constexpr (std::is_convertible_v<const TName&, std::string_view>) {
        return key.value_or(std::string_view(name));
    } else {
        assert(key.has_value() && "a settings hook names a setting member of its own block");
        return key.value_or(std::string_view{});
    }
}

// an argument that names a member; text as a literal, a pointer or a `std::string_view` takes the text form
template<typename T>
concept MemberName = !std::is_array_v<T> && !std::is_pointer_v<T> && !std::same_as<std::remove_cv_t<T>, std::string_view>;

// one member of the block's `Status` as a key and its value
struct StatusValue {
    std::string_view key;
    pmt::Value       value{};
};

} // namespace detail

} // namespace gr::settings

namespace gr {

/**
 * @brief What a check hook returns for settings it refuses: `Refused(member, reason)` names the setting at fault,
 * `Refused(reason)` names none, and `add` collects several. A refusal that holds no entry refuses nothing.
 *
 * A refusal that names no setting is reported against each setting the call changes; at the block's setup it stays
 * against the block.
 */
struct Refused {
    struct Entry {
        const void* field = nullptr; // the member named
        std::string key{};           // the key named by text, for an entry with no member
        std::string reason{};
    };

    std::vector<Entry> entries{};

    Refused() = default;
    explicit Refused(std::string_view reason) { add(reason); }
    Refused(std::string_view key, std::string_view reason) { add(key, reason); }
    template<settings::detail::MemberName TMember>
    Refused(const TMember& member, std::string_view reason) {
        add(member, reason);
    }

    void add(std::string_view reason) { entries.push_back(Entry{.reason = std::string(reason)}); }
    void add(std::string_view key, std::string_view reason) { entries.push_back(Entry{.key = std::string(key), .reason = std::string(reason)}); }
    // a text that is no member of the block names the key by its text
    template<settings::detail::MemberName TMember>
    void add(const TMember& member, std::string_view reason) {
        Entry entry{.field = std::addressof(member), .reason = std::string(reason)};
        if constexpr (std::is_convertible_v<const TMember&, std::string_view>) {
            entry.key = std::string(std::string_view(member));
        }
        entries.push_back(std::move(entry));
    }
};

/**
 * @brief The settings of one block: the pending changes, the values in force, the record of keys a caller gave, and
 * the calls that check, stage, apply and read them.
 *
 * Every change enters by one check and merge, and a batch merged while another applied is checked again as it is taken;
 * one apply puts the pending changes in force and calls the block's settings hook. A block no graph holds and that does not run applies each call on the caller's thread; a running block's
 * changes wait for its applying thread, which applies them before its work.
 *
 * One mutex guards the settings. It is held while a call is checked and merged and while an apply takes and records
 * its batch, and released while the apply and reset hooks run, so that a read, a check or a merge on another thread
 * goes on during a hook. One apply runs at a time: an apply that finds another under way leaves its changes to it. An
 * apply on a host's thread takes each change merged meanwhile as its next batch; a work call applies one batch and
 * leaves the rest to the next work call. A work call takes the mutex only by a try, except for a tag on a block that
 * reads tags and for the setup of a block used alone: one that finds the mutex held, or an apply under way on another
 * thread, applies nothing and does no work, and the next work call applies.
 */
struct SettingsBase {
private:
    using ValueMap = settings::ValueMap;
    using KeySet   = settings::KeySet;
    using Timeout  = settings::Timeout;
    using Values   = settings::Values;
    using Value    = settings::Value;
    using Rejected = settings::Rejected;

    friend struct settings::detail::CompositeSettings;

    struct AppliedBatch;

    const settings::detail::DeclarationTable& _table;
    void*                                     _block;
    property_map                              _constructedWith;
    ValueMap                                  _coreFields{}; // the fields of the keys the core declares, read and written under the block lock

    mutable std::mutex              _lock;    // every member below that names no other guard; released while a hook runs
    mutable std::condition_variable _settled; // an apply ended or the state moved: a set() waiting for its batch, and a call waiting for the apply under way, test again

    ValueMap                                                             _inForce{};
    settings::detail::PendingChanges                                     _pending{};
    const settings::detail::PendingChanges*                              _applying = nullptr; // the batch of the apply under way, from its take to its record
    std::thread::id                                                      _applyingThread{};   // the thread that runs the apply under way, set and cleared with `_applying`
    ValueMap                                                             _record{};
    std::uint64_t                                                        _nextBatch     = 1U;
    std::uint64_t                                                        _applyingBatch = 0U;
    std::uint64_t                                                        _appliedBatch  = 0U;
    std::map<std::string, settings::detail::Failure, std::less<>>        _failures{};
    std::map<std::string, settings::detail::PublishedValue, std::less<>> _published{}; // each `Status` key a read returns, published or copied
    std::map<std::string, std::string, std::less<>>                      _couplings{}; // setting's tag key to the tag key that sets it
    std::atomic<std::uint8_t>                                            _ownLevel{kNoLevel};
    settings::detail::BlockState                                         _state       = settings::detail::BlockState::stopped;
    bool                                                                 _fieldsEnded = false; // the block's base destructor runs: its own members are destroyed
    ValueMap                                                             _storedDefaults{};
    std::atomic<bool>                                                    _setUp{false}; // written under the block lock; a work call's test of it takes none
    Rejected                                                             _notReady{};   // what holds the block not ready after its setup; block lock
    settings::detail::GraphLink*                                         _graphLink = nullptr;
    std::atomic<settings::detail::SchedulerLink*>                        _schedulerLink{nullptr};  // read without the block lock: a nested scheduler reads its parent's level and timeout through it
    std::atomic<bool>                                                    _hasWork{true};           // a change, a reset or a tag's inner keys wait, or the block is not set up: the work call's one test
    property_map                                                         _toForward{};             // the tag keys the next work call forwards: written under the block lock by an apply and by a tag's translation
    AppliedBatch*                                                        _hookBatch = nullptr;     // the batch whose apply hook runs, for its run: its forwards and the keys it fails, written on the applying thread
    std::uint64_t                                                        _runBatch  = 0U;          // the batch of the latest start or resume
    ValueMap                                                             _runKeys{};               // each key that waited for the latest start or resume with the value sent; an empty value for a key the device lacks
    settings::detail::CompositeSettings*                                 _composite = nullptr;     // the parameters of a recipe composite, whose own keys these settings are
    std::atomic<settings::detail::CompositeSettings*>                    _compositeEntry{nullptr}; // the composite whose input enters at this block; written under the block lock
    std::map<std::string, std::string, std::less<>>                      _innerTagKeys{};          // inner tag key to the setting it sets; block lock
    std::atomic<bool>                                                    _readsTags{false};        // a coupling, an inner tag key or a composite entry makes the block read a tag; written under the block lock
    mutable std::atomic<bool>                                            _statusWanted{false};     // a work call copies the block's `Status` while set

    static constexpr std::uint8_t kNoLevel = 0xFFU;

protected:
    SettingsBase(const settings::detail::DeclarationTable& table, void* block, property_map constructedWith);
    // takes the state of `other`, whose block moved to `block`, as a moved block takes its settings
    SettingsBase(SettingsBase&& other, void* block) noexcept;

public:
    SettingsBase(const SettingsBase&)            = delete;
    SettingsBase& operator=(const SettingsBase&) = delete;
    SettingsBase& operator=(SettingsBase&&)      = delete;
    virtual ~SettingsBase()                      = default;

    [[nodiscard]] std::expected<Values, Rejected> set(const property_map& changes, Timeout timeout = std::nullopt);
    [[nodiscard]] std::expected<Values, Rejected> set(std::string_view key, pmt::Value value, Timeout timeout = std::nullopt);

    // Refuses as `set` would and stores nothing. On a block not yet set up it first runs the setup, apply hook included,
    // and is not const for that. Its own judgment runs no apply hook: a setup the apply hook refused stays refused until
    // the call gives a value that refusal names.
    [[nodiscard]] std::expected<void, Rejected> check(const property_map& changes);

    // nothing when the block is ready; else what holds it: a setting no caller gave a valid value, or the check's
    // refusal of the settings it holds. A `set` that makes the settings valid makes the block ready
    [[nodiscard]] std::expected<void, Rejected> ready();

    [[nodiscard]] std::expected<Value, Rejected>  get(std::string_view key) const;
    [[nodiscard]] std::expected<Values, Rejected> get(std::span<const std::string> keys = {}) const;

    template<typename T>
    [[nodiscard]] std::expected<T, Rejected> get(std::string_view key) const {
        return get(key).and_then([](const Value& entry) { return entry.as<T>(); }).transform_error([key](Rejected rejected) {
            for (settings::Rejection& entry : rejected) {
                entry.key = std::string(key);
            }
            return rejected;
        });
    }

    // the settings a call may name, block-wide and each member key the block holds; read-only keys are left out
    [[nodiscard]] std::set<std::string> writableMembers() const;

    // a set of the values in force when the block's initialization ended, then the reset hook
    std::expected<Values, Rejected> resetDefaults(Timeout timeout = std::nullopt);

    // couples settings to tag keys: setting to `domain:name`; an empty key removes the coupling; a tag that carries the
    // key sets the setting from its sample on
    [[nodiscard]] std::expected<void, Rejected> setTagCouplings(const property_map& couplings);
    [[nodiscard]] property_map                  tagCouplings() const;

    // stages `changes` as a `set` that does not wait; a refusal refuses every key, and the keys refused are returned
    [[nodiscard]] property_map setStaged(const property_map& changes);
    [[nodiscard]] property_map stagedParameters() const { return pendingValues(); } // each change waiting to apply
    [[nodiscard]] property_map activeParameters() const { return settings::heldValues(get()); }
    // the values a reset returns to, of `keys` or of every key; none for a key that has none
    [[nodiscard]] std::optional<property_map> getStored(std::span<const std::string> keys = {}) const;
    [[nodiscard]] std::optional<pmt::Value>   getStored(const std::string& key) const;
    void                                      storeDefaults() { storeInForceAsDefaults(); }
    // a member the settings hook assigns is read when the hook returns, so nothing is left to copy
    void updateActiveParameters() noexcept {}

    // the framework's calls, for the block, its graph, its scheduler and core's tools; a holder of the block calls the
    // block's own `set`, `get` and the others. The block author's calls come first.

    // the value the block now holds for the `Status` key `key`, from any of its threads, with `reason`: a read returns it
    // at once. For a setting, or from a settings hook, it changes nothing and notifies a failure: the apply hook assigns
    // the setting
    void publish(std::string_view key, pmt::Value value, std::string_view reason = {});
    // the device refused `key`: in the apply hook, a failure of any key or status value takes back each key the batch
    // changed, as a throw does, and at the setup refuses the block as a refused constructed value does; in a start, it
    // marks a key the device lacks; elsewhere the key fails and keeps its value in force
    void fail(std::string_view key, std::string_view reason);
    template<settings::detail::MemberName TMember>
    void fail(const TMember& member, std::string_view reason) {
        fail(settings::detail::keyNamed(_table, _block, member), reason);
    }
    // the copy of the block's `Status` a host reads, on the block's own thread: each value that differs from the copy
    // before becomes the value a read returns, and one that replaces a value is announced
    void copyStatus();
    // `copyStatus` at the end of a work call, which waits for no lock: a copy that finds the lock held is left to the next work call
    void copyStatusInWork();
    // a watcher follows the block's `Status`, or a host read a status value since the last copy; one relaxed load
    [[nodiscard]] bool statusWanted() const noexcept { return _statusWanted.load(std::memory_order_relaxed); }
    // from the settings hook, on the applying thread; what the hook forwards at the block's setup is dropped
    void forwardTag(std::string_view tagKey, pmt::Value value);

    // a block's settings initialize at its first `set`, `check` or work call; a graph that adds the block and a
    // scheduler built alone initialize them here, to refuse a constructed value at once. Settings that fail for a
    // reason other than a constructed value leave the block not ready, and `init()` succeeds
    std::expected<void, Rejected> init();
    [[nodiscard]] bool            heldNotReady() const;
    // the pending changes apply unless another thread holds the lock or applies; with nothing pending it reads one atomic
    // flag; it returns the failed keys
    Rejected applyStagedParameters() {
        if (!_hasWork.load(std::memory_order_acquire)) [[likely]] {
            return {};
        }
        return applyWhenDue(false, nullptr).value_or(Rejected{});
    }
    // writes the block's metadata from its declarations; checks nothing and calls no hook
    void describe();
    void moveState(settings::detail::BlockState state);
    void endFields(); // from the block's base destructor: no later copy reads the block's `Status`
    // a start or a resume up to the start hook: the changes held while the block did not run apply; returns what holds
    // the block not ready, which refuses the run
    [[nodiscard]] Rejected beginRun(bool isStart);
    // each key of the latest start or resume that failed or is still pending
    [[nodiscard]] Values runOutcome() const;
    void                 attachGraph(settings::detail::GraphLink* link);
    void                 detachGraph(const settings::detail::GraphLink* link); // when `link` is the one attached
    void                 attachScheduler(settings::detail::SchedulerLink* link);
    void                 detachScheduler(settings::detail::SchedulerLink* link); // when `link` is the one attached
    // the keys a saved graph writes: the record with the given keys waiting to apply over it; before `init()` the constructed values
    [[nodiscard]] property_map savedValues() const;
    // whether a caller gave `key` at construction, by `set()` or from a saved graph; a default or a value only a tag sent
    // is not given
    [[nodiscard]] bool isGiven(std::string_view key) const;
    template<settings::detail::MemberName TMember>
    [[nodiscard]] bool isGiven(const TMember& member) const {
        return isGiven(settings::detail::keyNamed(_table, _block, member));
    }
    [[nodiscard]] bool hasWork() const noexcept { return _hasWork.load(std::memory_order_acquire); }
    // the work call's test, which waits for no lock: another thread holds the lock or runs an apply
    [[nodiscard]] bool lockedOrApplying() const;
    // a work call's apply, which takes the lock by a try, except at the setup of a block used alone: the tag keys the call
    // forwards, or none when it leaves the changes to its next call, or to a start or a resume
    [[nodiscard]] std::optional<property_map>      applyInWork();
    [[nodiscard]] settings::detail::SchedulerLink* schedulerLink() const noexcept { return _schedulerLink.load(std::memory_order_acquire); }
    // the level key's value in force when it names a level, read without the block lock
    [[nodiscard]] std::optional<settings::NotificationLevel> ownLevel() const noexcept {
        const std::uint8_t own = _ownLevel.load(std::memory_order_relaxed);
        return own == kNoLevel ? std::nullopt : std::optional(static_cast<settings::NotificationLevel>(own));
    }
    [[nodiscard]] const property_map& constructedWith() const noexcept { return _constructedWith; }
    // `composite` holds the parameters of the recipe composite whose own keys these settings are, and outlives every call on them
    void attachComposite(settings::detail::CompositeSettings* composite) noexcept { _composite = composite; }

    // the check and the merge in one hold of the block lock. `tagSets` names the keys a tag sets, which the merge leaves
    // ungiven; it is null for any other source
    [[nodiscard]] std::expected<settings::detail::Merged, Rejected> checkAndMerge(const property_map& changes, const KeySet* tagSets, bool reset);
    // a merge that applies at the call applies now, or with the apply under way, and the lock stays held for the caller's
    // answer; none for a merge that waits for a work call or a start
    [[nodiscard]] std::optional<std::unique_lock<std::mutex>> applyAtCall(const settings::detail::Merged& merged);
    // a tag's settings, each by its full key, and its reset mark; returns the refusals it notified
    Rejected tagEnters(const property_map& coupled, bool resetDefaults);
    // a tag as the stream carries it: each coupled key it holds, and its reset key
    Rejected tagEnters(const property_map& tagMap);

    // each refused key as an error notification, for a call no caller waits for
    void notifyRefused(const Rejected& refused) const;
    // the values in force become the ones a reset returns to
    void storeInForceAsDefaults();
    // each change waiting to apply, with its value
    [[nodiscard]] property_map pendingValues() const;

private:
    // the check takes the block's `Settings` filled from `proposed`, the value each writable key would hold after the call
    [[nodiscard]] virtual std::optional<Refused> runCheckHook(const ValueMap& proposed) const = 0;
    // the apply hook takes the block's own `Settings`, and may take the `Settings` before the change. `changed` holds the
    // keys whose value the batch changed. `before` holds each key's value before the change, the value a read returned
    // for a key the batch wrote, and is null at the setup
    virtual void runSettingsApplyHook(const property_map& changed, const ValueMap* before) = 0;
    // a merged block's path in place of the apply hook: each changed key at its value now in force goes to its members, and
    // a key a member refuses or fails fails the merged block's key
    [[nodiscard]] virtual std::expected<void, Rejected> runMembersApply(const property_map& changed) = 0;
    virtual void                                        runResetHook()                               = 0;
    // each writable setting of the block's `Settings` at the value a default-constructed `Settings` holds
    [[nodiscard]] virtual ValueMap structDefaults() const = 0;
    // the members of the block's `Status` that changed since the copy before, every member at the first copy
    [[nodiscard]] virtual std::vector<settings::detail::StatusValue> changedStatus()    = 0;
    virtual void                                                     describeBlock()    = 0;
    [[nodiscard]] virtual std::string                                uniqueName() const = 0;

    using Lock = std::unique_lock<std::mutex>;

    [[nodiscard]] std::optional<pmt::Value> readField(const settings::detail::Declaration& declaration) const;
    [[nodiscard]] bool                      writeField(const settings::detail::Declaration& declaration, const pmt::Value& value);
    [[nodiscard]] ValueMap                  readFields(bool fixed) const; // the fixed keys' fields, or every other key's
    [[nodiscard]] ValueMap                  sourceBeforeInit() const;
    [[nodiscard]] std::optional<pmt::Value> heldValue(std::string_view key) const; // the value a read of the key returns
    [[nodiscard]] bool                      holdsInForce(std::string_view key, const pmt::Value& value) const;

    // the setup over the constructed values with `changes` over them, merged and applied with `store` when it passes;
    // under `lock`, which the apply hook's run releases
    [[nodiscard]] settings::detail::SetUpVerdict setUpWith(Lock& lock, const property_map& changes, bool store);
    // a `set` or a `check` on a block that is not set up, judged whole as its setup; none when the block is set up meanwhile
    [[nodiscard]] std::optional<std::expected<Values, Rejected>> setUpByCall(const property_map& changes, bool store);
    void                                                         awaitApply(Lock& lock) const; // until no apply is under way
    // none when another thread holds the lock or runs an apply, or, for a work call, when a graph's block does not run:
    // a start or a resume applies what waited meanwhile. `forwarded`, when given, receives the tag keys to forward, taken
    // while the block lock is held
    [[nodiscard]] std::optional<Rejected> applyWhenDue(bool inWork, property_map* forwarded);
    // under the block lock the caller holds through its merge, with the check hook
    [[nodiscard]] std::expected<settings::detail::CheckedCall, Rejected> checkChanges(const property_map& changes);
    [[nodiscard]] bool                                                   runsOrStarts() const;
    [[nodiscard]] settings::detail::CheckedCall                          convertChanges(const property_map& changes, Rejected& entries) const; // each key sent in its type, within its limits
    void                                                                 holdToRunRules(settings::detail::CheckedCall& checked, Rejected& entries) const;
    [[nodiscard]] Rejected                                               checkHookRefusals(const ValueMap& converted) const;
    [[nodiscard]] std::optional<pmt::Value>                              valueBeforeCall(std::string_view key) const;
    // the check hook over the values in force with the call's `converted` values over them
    [[nodiscard]] std::expected<void, Rejected> runCheck(const ValueMap& converted) const;
    [[nodiscard]] Rejected                      refusedDefaults(const KeySet& given) const;                                    // each declared default of a key not given that its own range refuses
    [[nodiscard]] Rejected                      notReadyAtSetUp(const ValueMap& declared, const KeySet& givenKeys) const;      // what holds a block not ready at its setup, before its check
    void                                        storeDefaults(const ValueMap& declared, const property_map& changes);          // the values a reset returns to
    [[nodiscard]] settings::detail::Merged      merge(const settings::detail::CheckedCall& checked, bool fromTag, bool reset); // in the hold of the check
    // `checkAndMerge` in the hold its caller takes
    [[nodiscard]] std::expected<settings::detail::Merged, Rejected> checkAndMergeHeld(const property_map& changes, const KeySet* tagSets, bool reset);
    // under `lock`, with no apply under way: the pending changes apply, and with `takesLaterMerges` each change merged
    // while a hook runs applies as a batch of its own after it; `lock` is released while a hook runs and while the graph
    // lists the ports again, and held again at the return
    Rejected apply(Lock& lock, bool takesLaterMerges = true);
    Rejected applyBatch(Lock& lock, settings::detail::GraphLink*& relist); // one batch; `relist` names the graph whose ports the batch moved

    [[nodiscard]] bool                       refusedOnRecheck(AppliedBatch& batch) const;    // the check over the values in force with the batch's over them; a refusal fails each key of the batch
    void                                     writeBatch(AppliedBatch& batch);                // the batch's keys into the fields, and which of them changed
    void                                     runApplyHook(Lock& lock, AppliedBatch& batch);  // without `lock`; a resize of a collection no port key sizes is taken back
    void                                     findAssigned(AppliedBatch& batch);              // the settings the apply hook assigned, each held to its limits
    void                                     takeBackFailures(AppliedBatch& batch);          // the keys a failure takes back write their values before
    void                                     recordBatch(const AppliedBatch& batch);         // after the values in force are read
    void                                     notifyChanges(const AppliedBatch& batch) const; // each key the batch changed, as an info notice
    [[nodiscard]] Values                     resultOf(std::uint64_t batch, const ValueMap& sent) const;
    [[nodiscard]] std::optional<std::string> failedReason(std::string_view key, std::uint64_t batch, const pmt::Value& sent) const;
    // under `lock`, until the merge's batch applies, the block's state moves, or `deadline`
    [[nodiscard]] Values awaitBatch(Lock& lock, const settings::detail::Merged& merged, std::optional<std::chrono::steady_clock::time_point> deadline);
    // false for a call with `noWait` or a negative timeout, or on a scheduler's worker thread: it waits for no apply
    [[nodiscard]] bool waitsForApply(Timeout timeout) const;
    // the end of a set()'s wait for its apply: its timeout, or the scheduler's default for one that names none; none past
    // the clock's range
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>  applyDeadline(std::chrono::steady_clock::time_point calledAt, Timeout timeout) const;
    [[nodiscard]] Values                                                finish(const settings::detail::Merged& merged, std::chrono::steady_clock::time_point calledAt, Timeout timeout);
    [[nodiscard]] Values                                                readValues() const; // under the block lock
    [[nodiscard]] std::expected<Values, Rejected>                       readOwn(std::span<const std::string> keys) const;
    void                                                                notify(settings::NotificationLevel level, settings::NotificationKind what, std::string_view key, std::string_view reason) const;
    [[nodiscard]] std::optional<settings::NotificationLevel>            threshold() const; // the lowest level notified; none for "off", own or inherited
    [[nodiscard]] bool                                                  passes(settings::NotificationLevel level) const;
    [[nodiscard]] bool                                                  inApplyHook() const noexcept;                  // under the block lock: this thread runs the apply hook
    [[nodiscard]] bool                                                  appliesHere() const noexcept;                  // under the block lock: this thread runs the apply under way
    [[nodiscard]] std::vector<std::pair<std::string_view, std::size_t>> unsizedCollectionSizes() const;                // each reflected port collection no port key sizes, with its size
    void                                                                restoreWritableFields(const ValueMap& fields); // reports each reflected field in `fields` that differs from its value in force, and writes that value back
    void                                                                refreshReadsTags();                            // under the block lock, after its couplings, inner tag keys or composite entry change
    void                                                                failOutsideHook(std::string_view key, std::string_view reason);
    void                                                                failAtStart(std::string_view key, std::string_view reason);
    void                                                                storeStatus(std::span<const settings::detail::StatusValue> values); // `copyStatus` under the block lock
};

namespace settings::detail {

/**
 * @brief The scope of a work call of a block that holds `Status`: at its end the block's `Status` is copied for a host
 * while a watcher follows it or a host read a status value since the last copy. The test is one load of one flag.
 */
struct StatusCopyAfterWork {
    SettingsBase& settings;

    explicit StatusCopyAfterWork(SettingsBase& blockSettings) noexcept : settings(blockSettings) {}
    StatusCopyAfterWork(const StatusCopyAfterWork&)            = delete;
    StatusCopyAfterWork& operator=(const StatusCopyAfterWork&) = delete;
    ~StatusCopyAfterWork() {
        if (settings.statusWanted()) [[unlikely]] {
            settings.copyStatusInWork();
        }
    }
};

/**
 * @brief The scope of a merged block's work function: at its end each member's `Status` is copied as the work call of a
 * block used alone copies it.
 *
 * `TMerged` calls `add()` once for each of its members' settings, at most `kCount` times.
 */
template<std::size_t kCount>
class MemberStatusCopies {
    std::array<SettingsBase*, kCount> _members{};
    std::size_t                       _nMembers = 0UZ;

public:
    template<typename TMerged>
    explicit MemberStatusCopies(TMerged& merged) noexcept {
        merged.collectMemberSettings(*this);
    }
    MemberStatusCopies(const MemberStatusCopies&)            = delete;
    MemberStatusCopies& operator=(const MemberStatusCopies&) = delete;
    ~MemberStatusCopies() {
        for (SettingsBase* member : std::span(_members).first(_nMembers)) {
            if (member->statusWanted()) [[unlikely]] {
                member->copyStatusInWork();
            }
        }
    }

    void add(SettingsBase& memberSettings) noexcept { _members[_nMembers++] = &memberSettings; }
};

} // namespace settings::detail

} // namespace gr

namespace gr::settings {

namespace detail {

// a type that names a member, whatever its signature, makes `&Probe<T>::name` ambiguous
struct HookNames {
    int applySettings;
    int checkSettings;
};
template<typename T>
struct HookNameProbe : T, HookNames {};

// a final type takes no probe, so it is tested by the member's address, which misses an overloaded or templated member
template<typename T>
concept NamesApplySettings = std::is_class_v<T> && ((std::is_final_v<T> && requires { &T::applySettings; }) || (!std::is_final_v<T> && !requires { &HookNameProbe<T>::applySettings; }));
template<typename T>
concept NamesCheckSettings = std::is_class_v<T> && ((std::is_final_v<T> && requires { &T::checkSettings; }) || (!std::is_final_v<T> && !requires { &HookNameProbe<T>::checkSettings; }));

template<typename TBlock>
concept ApplyTakesNothing = requires { static_cast<void (TBlock::*)()>(&TBlock::applySettings); };
template<typename TMember>
using MemberValueType = std::remove_cv_t<typename FieldValue<unwrap_if_wrapped_t<std::remove_cvref_t<typename TMember::Type>>>::type>;

// a setting of the block's `Settings` that a caller writes, which the check and the apply hook read
template<typename TMember>
inline constexpr bool kWritableInStruct = TMember::kInStruct && !TMember::kInStatus && kIsSettingField<MemberValueType<TMember>> && !std::is_const_v<typename TMember::Type> && !gr::meta::is_immutable<std::remove_cvref_t<typename TMember::Type>>::value;

// a value of the block's `Status`, which the block reports
template<typename TMember>
inline constexpr bool kStatusMember = TMember::kInStatus && kIsSettingField<MemberValueType<TMember>>;

} // namespace detail

template<typename TBlock>
concept HasSettingsCheck = detail::CheckTakesSettingsStruct<TBlock>;

template<typename TBlock>
concept HasSettingsApply = detail::ApplyTakesSettings<TBlock> || detail::ApplyTakesSettingsAndOld<TBlock> || detail::SettingsChangedTakesMaps<TBlock> || detail::SettingsChangedForwards<TBlock>;

template<typename TBlock>
concept HasSettingsReset = requires(TBlock& block) { block.reset(); };

/**
 * @brief The settings of one block of type TBlock: its declarations, its fields and its hooks.
 *
 * Both hooks need the block to reflect one member of type `Settings`, whatever its name. The check hook runs under the
 * block's settings lock, on the caller's thread and, for a change merged while an apply ran, again on the applying thread
 * as its batch is taken: `std::optional<gr::Refused> checkSettings(const Settings& s) const`.
 * Core may call it often, for a `check` that stores nothing as for a `set`: it reads its argument alone, changes nothing
 * in the block, and returns quickly; the compiler refuses one that is not `const`. The settings hook runs on the
 * applying thread under that lock: `void applySettings(Settings& s)` or `void applySettings(Settings& s, const Settings& old)`, with `s` const
 * where the hook assigns nothing. `s` is the block's own member, which holds the new values; `old` holds the values
 * before them, and at the setup the declared defaults. For the hook's call `s.x.changed()` tells whether the batch
 * changed the `Annotated` setting `x`; at the setup every setting is changed. Each hook is optional, and `reset()` runs
 * after a reset's defaults apply. A rule about values lives in the check hook, which refuses the whole call before a
 * write; the apply hook fails a key, by `fail` or a throw, only where doing the thing fails. A throw from the check is
 * its refusal naming no setting, with the thrown message; one from the apply fails each key the call changed. A block
 * may define the older hook in place of the apply hook: `void settingsChanged(const property_map& old, const
 * property_map& new)`, with the changed settings' values before and after, or with a third `property_map&` whose
 * entries it forwards as a tag. On a scheduler the core's `applySchedulerSettings()` applies the keys of
 * `SchedulerSettings` before the scheduler's hook.
 */
template<typename TBlock>
struct BlockSettingsOf : SettingsBase {
private:
    TBlock&               _block;
    std::shared_ptr<void> _statusCopied{}; // the block's `Status` as reported last, held by pointer since `TBlock` is incomplete here

public:
    BlockSettingsOf(TBlock& block, property_map constructedWith) : SettingsBase(detail::declarationTable<TBlock>(), std::addressof(block), std::move(constructedWith)), _block(block) {
        static_assert(!detail::ApplyTakesNothing<TBlock>, "the settings hook takes the block's settings, as `void applySettings(Settings& s)` or `void applySettings(Settings& s, const Settings& old)`");
        static_assert(!detail::NamesApplySettings<TBlock> || HasSettingsApply<TBlock> || detail::ApplyTakesNothing<TBlock>, "the settings hook is `void applySettings(Settings& s)` or `void applySettings(Settings& s, const Settings& old)`, with `s` const where it assigns nothing");
        static_assert(!(detail::ApplyTakesSettings<TBlock> || detail::ApplyTakesSettingsAndOld<TBlock>) || detail::holdsSettingsStruct<TBlock>(), "an apply hook that takes `Settings& s` needs the block to reflect a member of type `Settings`");
        static_assert(!detail::NamesCheckSettings<TBlock> || HasSettingsCheck<TBlock>, "the check hook is `std::optional<gr::Refused> checkSettings(const Settings& s) const`");
        static_assert(!detail::CheckTakesSettingsStruct<TBlock> || detail::holdsSettingsStruct<TBlock>(), "a check that takes `const Settings& s` needs the block to reflect a member of type `Settings`");
    }

    // the settings of a block moved to `newOwner`, taken from the settings of the block it moved from
    BlockSettingsOf(TBlock& newOwner, BlockSettingsOf&& other) noexcept : SettingsBase(std::move(other), std::addressof(newOwner)), _block(newOwner), _statusCopied(std::move(other._statusCopied)) {}

private:
    [[nodiscard]] std::expected<void, settings::Rejected> runMembersApply([[maybe_unused]] const property_map& changed) override {
        if constexpr (detail::AppliesToMembers<TBlock>) {
            return _block.applyToMembers(changed);
        } else {
            return {};
        }
    }

    [[nodiscard]] std::optional<Refused> runCheckHook([[maybe_unused]] const settings::ValueMap& proposed) const override {
        if constexpr (detail::CheckTakesSettingsStruct<TBlock>) {
            return checkProposedStruct(proposed);
        } else {
            return std::nullopt;
        }
    }

    // the check judges a `Settings` filled from the proposed values, the state the call would put in force, never a copy
    // of the block's own `Settings`; a refusal that names a member of the copy names its key
    [[nodiscard]] std::optional<Refused> checkProposedStruct(const settings::ValueMap& proposed) const {
        typename TBlock::Settings filled{};
        detail::forEachFlatMember<TBlock>([&proposed, &filled]<typename TMember>(TMember) {
            if constexpr (detail::kWritableInStruct<TMember>) {
                if (const auto value = proposed.find(TMember::kName.view()); value != proposed.end()) {
                    std::ignore = detail::writeMember(TMember::inStruct(filled), value->second);
                }
            }
        });
        std::optional<Refused> refused = std::as_const(_block).checkSettings(std::as_const(filled));
        if (!refused) {
            return refused;
        }
        for (Refused::Entry& entry : refused->entries) {
            detail::forEachFlatMember<TBlock>([&entry, &filled]<typename TMember>(TMember) {
                if constexpr (TMember::kInStruct && !TMember::kInStatus) {
                    if (entry.field == std::addressof(TMember::inStruct(filled))) {
                        entry.field = nullptr;
                        entry.key   = std::string(TMember::kName.view());
                    }
                }
            });
        }
        return refused;
    }

    void runSettingsApplyHook([[maybe_unused]] const property_map& changed, [[maybe_unused]] const settings::ValueMap* before) override {
        if constexpr ((detail::ApplyTakesSettings<TBlock> || detail::ApplyTakesSettingsAndOld<TBlock> || detail::AppliesSchedulerSettings<TBlock>) && detail::holdsSettingsStruct<TBlock>()) {
            typename TBlock::Settings& own = detail::settingsStructOf(_block);
            const ChangedForHook       marks(own, before == nullptr ? nullptr : &changed);
            if constexpr (detail::ApplyTakesSettingsAndOld<TBlock> || detail::AppliesSchedulerSettings<TBlock>) {
                const typename TBlock::Settings old = settingsBefore(before);
                if constexpr (detail::AppliesSchedulerSettings<TBlock>) {
                    _block.applySchedulerSettings(own, old);
                }
                if constexpr (detail::ApplyTakesSettingsAndOld<TBlock>) {
                    _block.applySettings(own, old);
                } else if constexpr (detail::ApplyTakesSettings<TBlock>) {
                    _block.applySettings(own);
                }
            } else {
                _block.applySettings(own);
            }
        } else if constexpr (detail::SettingsChangedTakesMaps<TBlock> || detail::SettingsChangedForwards<TBlock>) {
            property_map oldSettings;
            if (before != nullptr) {
                for (const auto& [key, value] : *before) {
                    oldSettings.insert_or_assign(std::pmr::string(key), value);
                }
            }
            if constexpr (detail::SettingsChangedForwards<TBlock>) {
                property_map forwardSettings;
                _block.settingsChanged(oldSettings, changed, forwardSettings);
                for (auto& [key, value] : forwardSettings) {
                    forwardTag(key, std::move(value));
                }
            } else {
                _block.settingsChanged(oldSettings, changed);
            }
        }
    }

    // each `Annotated` setting of `own` reads changed for the life of the object: all of them for a null `changed`, else
    // those `changed` names. The flags clear when the hook returns or throws. `TSettings` is `TBlock::Settings`, named
    // as a template parameter since `TBlock` is incomplete where the class is instantiated
    template<typename TSettings>
    struct ChangedForHook {
        TSettings& own;

        ChangedForHook(TSettings& ownSettings, const property_map* changed) : own(ownSettings) {
            markChanged(own, [changed](std::string_view key) { return changed == nullptr || changed->contains(key); });
        }
        ChangedForHook(const ChangedForHook&)            = delete;
        ChangedForHook& operator=(const ChangedForHook&) = delete;
        ~ChangedForHook() {
            markChanged(own, [](std::string_view) { return false; });
        }
    };

    template<typename TSettings>
    static void markChanged(TSettings& own, auto isChanged) {
        detail::forEachFlatMember<TBlock>([&own, &isChanged]<typename TMember>(TMember) {
            if constexpr (TMember::kInStruct && !TMember::kInStatus && AnnotatedType<std::remove_cvref_t<typename TMember::Type>> && !std::is_const_v<std::remove_reference_t<typename TMember::Type>>) {
                TMember::inStruct(own)._changed = isChanged(TMember::kName.view());
            }
        });
    }

    // the `Settings` the block held before the change, converted from the values the apply restores on a throw; the
    // declared defaults at the setup
    [[nodiscard]] static auto settingsBefore(const settings::ValueMap* before) {
        typename TBlock::Settings old{};
        if (before == nullptr) {
            return old;
        }
        detail::forEachFlatMember<TBlock>([before, &old]<typename TMember>(TMember) {
            if constexpr (detail::kWritableInStruct<TMember>) {
                if (const auto value = before->find(TMember::kName.view()); value != before->end()) {
                    std::ignore = detail::writeMember(TMember::inStruct(old), value->second);
                }
            }
        });
        return old;
    }

    [[nodiscard]] settings::ValueMap structDefaults() const override {
        settings::ValueMap defaults;
        if constexpr (detail::holdsSettingsStruct<TBlock>()) {
            const typename TBlock::Settings constructed{};
            detail::forEachFlatMember<TBlock>([&constructed, &defaults]<typename TMember>(TMember) {
                if constexpr (detail::kWritableInStruct<TMember>) {
                    defaults.insert_or_assign(std::string(TMember::kName.view()), detail::storedValue(detail::undecorated(TMember::inStruct(constructed))));
                }
            });
        }
        return defaults;
    }

    void runResetHook() override {
        if constexpr (HasSettingsReset<TBlock>) {
            _block.reset();
        }
    }

    // the block's member of its type `Status`
    [[nodiscard]] static const auto& statusOf(const TBlock& block) {
        constexpr std::size_t kIdx = static_cast<std::size_t>(std::ranges::find(detail::kOuterKinds<TBlock>, detail::OuterKind::status) - detail::kOuterKinds<TBlock>.begin());
        return refl::data_member<kIdx>(block);
    }

    // the status values that differ from their copy in `copied`, each then copied there; a type without `==` counts as
    // changed; a not-a-number that stays one, alone, in a list or in a complex number, does not. A value the block gave by
    // `publish()` on an unchanged key of its `Status` stays
    void collectChangedStatus(auto& copied, std::vector<detail::StatusValue>& values) {
        detail::forEachFlatMember<TBlock>([this, &copied, &values]<typename TMember>(TMember) {
            if constexpr (detail::kStatusMember<TMember>) {
                const auto& now    = TMember::of(std::as_const(_block));
                auto&       before = TMember::inStruct(copied);
                if constexpr (std::equality_comparable<std::remove_cvref_t<decltype(detail::undecorated(now))>>) {
                    if (detail::sameNumber(detail::undecorated(now), detail::undecorated(before))) {
                        return;
                    }
                }
                values.push_back(detail::StatusValue{.key = TMember::kName.view(), .value = detail::storedValue(detail::undecorated(now))});
                before = now;
            }
        });
    }

    // every status value of the block
    void collectStatus(std::vector<detail::StatusValue>& values) const {
        detail::forEachFlatMember<TBlock>([this, &values]<typename TMember>(TMember) {
            if constexpr (detail::kStatusMember<TMember>) {
                values.push_back(detail::StatusValue{.key = TMember::kName.view(), .value = detail::storedValue(detail::undecorated(TMember::of(std::as_const(_block))))});
            }
        });
    }

    // the members are compared in their own types: an unchanged `Status` costs no conversion to a `pmt::Value` and no
    // allocation
    [[nodiscard]] std::vector<detail::StatusValue> changedStatus() override {
        std::vector<detail::StatusValue> values;
        if constexpr (detail::holdsStatusStruct<TBlock>()) {
            using Status = typename TBlock::Status;
            if constexpr (std::is_copy_constructible_v<Status> && std::is_copy_assignable_v<Status>) {
                if (_statusCopied == nullptr) {
                    _statusCopied = std::make_shared<Status>(statusOf(_block));
                    collectStatus(values);
                } else {
                    collectChangedStatus(*static_cast<Status*>(_statusCopied.get()), values);
                }
            } else {
                collectStatus(values);
            }
        }
        return values;
    }

    void describeBlock() override { detail::describe(_block); }

    [[nodiscard]] std::string uniqueName() const override { return std::string(detail::undecorated(_block.unique_name)); }
};

} // namespace gr::settings

#endif // GNURADIO_SETTINGS_HPP
