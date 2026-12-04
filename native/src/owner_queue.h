#pragma once
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

// The order in which a model owner serves its requests. The owner has one engine slot,
// so one request runs at a time. A request is interactive (the user waits for it) or background (unattended work).
//   - Interactive requests run first, in the order they came.
//   - A background request runs only when no interactive request waits and the hold time is over. The hold time
//     starts when an interactive request ends: an agent turn of the user is followed by a tool call and the next
//     request, and background work must not run between the two.
//   - Only one background request waits or runs at a time. A second one is refused: its client asks again later.
//   - An interactive request that comes while a background request runs makes should_preempt() true: the owner then
//     stops the background request at the next token.
// The queue holds no engine and no socket, so it can be tested alone. Times are seconds on any steady clock.
namespace llm {

template <typename Job>
class request_queue {
public:
    explicit request_queue(double hold_s = 20.0) : hold_s_(hold_s) {}

    void push_interactive(Job job) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            interactive_.push_back(std::move(job));
        }
        cv_.notify_all();
    }

    // False when a background request waits or runs already.
    bool offer_background(Job job) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (background_ || running_ == kind::background) return false;
            background_ = std::move(job);
        }
        cv_.notify_all();
        return true;
    }

    // The next request to serve, or nothing. Marks it as the one that runs.
    std::optional<Job> take(double now) {
        std::lock_guard<std::mutex> lk(mu_);
        if (running_ != kind::none) return std::nullopt;
        if (!interactive_.empty()) {
            Job j = std::move(interactive_.front());
            interactive_.pop_front();
            running_ = kind::interactive;
            return j;
        }
        if (background_ && now - last_interactive_end_ >= hold_s_) {
            Job j = std::move(*background_);
            background_.reset();
            running_ = kind::background;
            return j;
        }
        return std::nullopt;
    }

    // The request that ran has ended.
    void on_done(double now) {
        std::lock_guard<std::mutex> lk(mu_);
        if (running_ == kind::interactive) last_interactive_end_ = now;
        running_ = kind::none;
    }

    // True while a background request runs and an interactive one waits.
    bool should_preempt() const {
        std::lock_guard<std::mutex> lk(mu_);
        return running_ == kind::background && !interactive_.empty();
    }

    // "idle", "interactive" or "background": what runs now.
    std::string busy() const {
        std::lock_guard<std::mutex> lk(mu_);
        return running_ == kind::interactive ? "interactive" : running_ == kind::background ? "background" : "idle";
    }

    // The requests that wait.
    size_t waiting() const {
        std::lock_guard<std::mutex> lk(mu_);
        return interactive_.size() + (background_ ? 1 : 0);
    }

    // Everything that waits, for an owner that stops. The queue is empty afterwards.
    std::deque<Job> drain() {
        std::lock_guard<std::mutex> lk(mu_);
        std::deque<Job> out = std::move(interactive_);
        interactive_.clear();
        if (background_) {
            out.push_back(std::move(*background_));
            background_.reset();
        }
        return out;
    }

    // Sleeps until a request is added, wake() is called, or the time is over.
    void wait(int milliseconds) {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(milliseconds));
    }

    void wake() { cv_.notify_all(); }

private:
    enum class kind { none, interactive, background };

    double hold_s_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> interactive_;
    std::optional<Job> background_;
    kind running_ = kind::none;
    double last_interactive_end_ = -1e9;
};

}  // namespace llm
