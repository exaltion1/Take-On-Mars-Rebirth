#pragma once

#include <atomic>
#include <exception>
#include <stdexcept>

namespace tkom {

// Keep a native callback's terminal outcome until its Enforce ticket consumes
// it. Retrying after a partial native write can apply the operation twice.
class NativeJobOnce {
public:
    void reset() noexcept {
        failure_ = nullptr;
        result_ = 0;
        state_.store(State::Pending, std::memory_order_relaxed);
    }

    template<class Callback>
    int run(Callback&& callback) {
        auto expected = State::Pending;
        if (!state_.compare_exchange_strong(expected, State::Running, std::memory_order_acq_rel))
            return result();
        try {
            result_ = callback();
            state_.store(State::Done, std::memory_order_release);
            return result_;
        } catch (...) {
            failure_ = std::current_exception();
            state_.store(State::Failed, std::memory_order_release);
            throw;
        }
    }

    int result() const {
        const auto state = state_.load(std::memory_order_acquire);
        if (state == State::Done) return result_;
        if (state == State::Failed) std::rethrow_exception(failure_);
        throw std::logic_error("Native callback has no terminal result");
    }

private:
    enum class State { Pending, Running, Done, Failed };
    std::atomic<State> state_{State::Pending};
    int result_ = 0;
    std::exception_ptr failure_;
};

} // namespace tkom
