#include "blackbox/storage/fault_injection.hpp"

#include <algorithm>

namespace blackbox::storage {

SyncFault FaultInjector::on_sync(std::uint64_t /*sequence*/) { return SyncFault::proceed; }

// ----------------------------------------------------------------------------------------------
// ScriptedFaultInjector
// ----------------------------------------------------------------------------------------------

void ScriptedFaultInjector::add_rule(const Rule& rule) {
    const std::lock_guard lock(mutex_);
    rules_.push_back(rule);
}

void ScriptedFaultInjector::at_write(std::uint64_t sequence, FaultDecision decision) {
    Rule rule;
    rule.sequence = sequence;
    rule.decision = decision;
    add_rule(rule);
}

void ScriptedFaultInjector::on_page(PageId page, FaultDecision decision, std::uint32_t times) {
    Rule rule;
    rule.page = page;
    rule.decision = decision;
    rule.times = times;
    add_rule(rule);
}

void ScriptedFaultInjector::on_kind(WriteKind kind, FaultDecision decision, std::uint32_t times) {
    Rule rule;
    rule.kind = kind;
    rule.decision = decision;
    rule.times = times;
    add_rule(rule);
}

void ScriptedFaultInjector::at_sync(std::uint64_t sequence, SyncFault fault) {
    const std::lock_guard lock(mutex_);
    sync_faults_.emplace_back(sequence, fault);
}

FaultDecision ScriptedFaultInjector::on_write(const WriteEvent& event) {
    const std::lock_guard lock(mutex_);
    FaultDecision decision = FaultDecision::proceed();
    for (Rule& rule : rules_) {
        if (rule.times == 0 || (rule.sequence && *rule.sequence != event.sequence) ||
            (rule.page && *rule.page != event.page) || (rule.kind && *rule.kind != event.kind)) {
            continue;
        }
        --rule.times;
        ++fired_;
        decision = rule.decision;
        break;
    }
    history_.push_back(Record{event, decision});
    return decision;
}

SyncFault ScriptedFaultInjector::on_sync(std::uint64_t sequence) {
    const std::lock_guard lock(mutex_);
    const auto it = std::find_if(sync_faults_.begin(), sync_faults_.end(),
                                 [sequence](const auto& entry) { return entry.first == sequence; });
    return it == sync_faults_.end() ? SyncFault::proceed : it->second;
}

std::vector<ScriptedFaultInjector::Record> ScriptedFaultInjector::history() const {
    const std::lock_guard lock(mutex_);
    return history_;
}

std::uint64_t ScriptedFaultInjector::fired() const {
    const std::lock_guard lock(mutex_);
    return fired_;
}

// ----------------------------------------------------------------------------------------------
// SeededFaultInjector
// ----------------------------------------------------------------------------------------------

SeededFaultInjector::SeededFaultInjector(const Config& config) noexcept : config_(config), state_(config.seed) {}

std::uint64_t SeededFaultInjector::next() noexcept {
    // SplitMix64 (Steele, Lea, Flood 2014): fully specified, so identical on every platform.
    std::uint64_t z = (state_ += 0x9E37'79B9'7F4A'7C15u);
    z = (z ^ (z >> 30)) * 0xBF58'476D'1CE4'E5B9u;
    z = (z ^ (z >> 27)) * 0x94D0'49BB'1331'11EBu;
    return z ^ (z >> 31);
}

FaultDecision SeededFaultInjector::on_write(const WriteEvent& event) {
    const std::lock_guard lock(mutex_);
    // Draw the same number of values for every write so that later decisions do not depend on
    // which earlier writes were eligible.
    const std::uint64_t roll = next() % 1'000'000u;
    const std::uint64_t shape = next();
    if (config_.data_pages_only && event.kind != WriteKind::data) {
        return FaultDecision::proceed();
    }
    if (roll < config_.tear_per_million) {
        ++tears_;
        if (config_.pattern == TearPattern::prefix) {
            // 0 .. 15 sectors: a tear that persisted all 16 would be an ordinary write.
            return FaultDecision::torn_prefix(static_cast<unsigned>(shape % kSectorsPerPage), config_.crash_on_tear);
        }
        // Any subset except "all sectors".
        const auto mask = static_cast<std::uint16_t>(shape % 0xFFFFu);
        return FaultDecision::torn(mask, config_.crash_on_tear);
    }
    if (roll < std::uint64_t{config_.tear_per_million} + config_.fail_per_million) {
        ++failures_;
        return FaultDecision::fail();
    }
    return FaultDecision::proceed();
}

std::uint64_t SeededFaultInjector::tears() const {
    const std::lock_guard lock(mutex_);
    return tears_;
}

std::uint64_t SeededFaultInjector::failures() const {
    const std::lock_guard lock(mutex_);
    return failures_;
}

}  // namespace blackbox::storage
