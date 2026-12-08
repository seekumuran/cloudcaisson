#include "blackbox/chaos/fail_point.hpp"

#include "blackbox/chaos/rng.hpp"

#include <string>
#include <utility>

namespace blackbox::chaos {
namespace {

class ChaosCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "bb-chaos"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<ChaosErrc>(value)) {
            case ChaosErrc::injected_fault: return "injected fault";
            case ChaosErrc::invalid_plan: return "invalid fault plan";
        }
        return "unknown bb-chaos error";
    }
};

thread_local FailPointSet* t_active = nullptr;

}  // namespace

const std::error_category& chaos_category() noexcept {
    static const ChaosCategory category;
    return category;
}

std::error_code make_error_code(ChaosErrc code) noexcept { return {static_cast<int>(code), chaos_category()}; }

const char* to_string(FailAction action) noexcept {
    switch (action) {
        case FailAction::off: return "off";
        case FailAction::error: return "error";
        case FailAction::crash: return "crash";
    }
    return "?";
}

bool parse_fail_action(std::string_view text, FailAction& out) noexcept {
    if (text == "off") {
        out = FailAction::off;
    } else if (text == "error") {
        out = FailAction::error;
    } else if (text == "crash") {
        out = FailAction::crash;
    } else {
        return false;
    }
    return true;
}

void FailPointSet::arm(std::string point, const FailPointSpec& spec) {
    const std::lock_guard lock(mutex_);
    armed_.insert_or_assign(std::move(point), Armed{spec, 0, 0});
}

void FailPointSet::disarm(std::string_view point) {
    const std::lock_guard lock(mutex_);
    if (const auto it = armed_.find(point); it != armed_.end()) {
        armed_.erase(it);
    }
}

void FailPointSet::clear() {
    const std::lock_guard lock(mutex_);
    armed_.clear();
}

bool FailPointSet::armed(std::string_view point) const {
    const std::lock_guard lock(mutex_);
    return armed_.find(point) != armed_.end();
}

FailAction FailPointSet::evaluate(std::string_view point) {
    const std::lock_guard lock(mutex_);
    auto hit = hits_.find(point);
    if (hit == hits_.end()) {
        hit = hits_.emplace(std::string(point), 0).first;
    }
    const std::uint64_t number = ++hit->second;
    const auto it = armed_.find(point);
    if (it == armed_.end()) {
        return FailAction::off;
    }
    Armed& a = it->second;
    if (a.spec.action == FailAction::off) {
        return FailAction::off;
    }
    if (++a.live_hits <= a.spec.skip) {
        return FailAction::off;
    }
    if (a.spec.times != 0 && a.fired >= a.spec.times) {
        return FailAction::off;
    }
    if (a.spec.probability_ppm < 1'000'000 && splitmix64(rng_) % 1'000'000 >= a.spec.probability_ppm) {
        return FailAction::off;
    }
    ++a.fired;
    firings_.push_back(FailPointFiring{std::string(point), a.spec.action, number});
    return a.spec.action;
}

std::uint64_t FailPointSet::hits(std::string_view point) const {
    const std::lock_guard lock(mutex_);
    const auto it = hits_.find(point);
    return it == hits_.end() ? 0 : it->second;
}

std::vector<FailPointFiring> FailPointSet::firings() const {
    const std::lock_guard lock(mutex_);
    return firings_;
}

std::uint64_t FailPointSet::fired() const {
    const std::lock_guard lock(mutex_);
    return firings_.size();
}

FailPointScope::FailPointScope(FailPointSet* set) noexcept : previous_(t_active) { t_active = set; }

FailPointScope::~FailPointScope() { t_active = previous_; }

FailPointSet* active_fail_points() noexcept { return t_active; }

std::error_code fail_point(std::string_view point) {
    FailPointSet* const set = t_active;
    if (set == nullptr) {
        return {};
    }
    switch (set->evaluate(point)) {
        case FailAction::off: return {};
        case FailAction::error: return ChaosErrc::injected_fault;
        case FailAction::crash: throw SimulatedCrash{std::string(point)};
    }
    return {};
}

}  // namespace blackbox::chaos
