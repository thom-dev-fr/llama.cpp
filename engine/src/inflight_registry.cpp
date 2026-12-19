#include "inflight_registry.hpp"
#include "chat_route_adapter.hpp"

#include <utility>

namespace llama_engine {

void inflight_registry::add_stream(stream_handle * s) {
    if (s == nullptr) return;
    std::lock_guard<std::mutex> lock(mtx_);
    streams_.insert(s);
}

void inflight_registry::remove_stream(stream_handle * s) {
    if (s == nullptr) return;
    std::lock_guard<std::mutex> lock(mtx_);
    streams_.erase(s);
}

inflight_registry::request_guard
inflight_registry::track_request(active_request * r) {
    if (r == nullptr) return request_guard{};
    {
        std::lock_guard<std::mutex> lock(mtx_);
        requests_.insert(r);
    }
    return request_guard{this, r};
}

void inflight_registry::erase_request_(active_request * r) {
    if (r == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        requests_.erase(r);
    }
    cv_drain_.notify_all();
}

inflight_registry::request_guard::~request_guard() {
    if (registry_ && req_) {
        registry_->erase_request_(req_);
    }
}

inflight_registry::request_guard::request_guard(request_guard && other) noexcept
    : registry_(other.registry_), req_(other.req_) {
    other.registry_ = nullptr;
    other.req_      = nullptr;
}

inflight_registry::request_guard &
inflight_registry::request_guard::operator=(request_guard && other) noexcept {
    if (this != &other) {
        if (registry_ && req_) {
            registry_->erase_request_(req_);
        }
        registry_ = other.registry_;
        req_      = other.req_;
        other.registry_ = nullptr;
        other.req_      = nullptr;
    }
    return *this;
}

inflight_registry::stream_call_guard inflight_registry::track_stream_call() {
    std::lock_guard<std::mutex> lock(mtx_);
    n_stream_calls_++;
    return stream_call_guard{this};
}

void inflight_registry::end_stream_call_() {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        n_stream_calls_--;
    }
    cv_drain_.notify_all();
}

inflight_registry::stream_call_guard::~stream_call_guard() {
    if (registry_) {
        registry_->end_stream_call_();
    }
}

inflight_registry::stream_call_guard::stream_call_guard(stream_call_guard && other) noexcept
    : registry_(other.registry_) {
    other.registry_ = nullptr;
}

inflight_registry::stream_call_guard &
inflight_registry::stream_call_guard::operator=(stream_call_guard && other) noexcept {
    if (this != &other) {
        if (registry_) {
            registry_->end_stream_call_();
        }
        registry_       = other.registry_;
        other.registry_ = nullptr;
    }
    return *this;
}

void inflight_registry::cancel_all() {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto * r : requests_) {
        r->cancelled.store(true);
    }
    for (auto * s : streams_) {
        s->cancelled.store(true);
    }
}

void inflight_registry::wait_upstream_idle() {
    std::unique_lock<std::mutex> lock(mtx_);
    cv_drain_.wait(lock, [&]() {
        return requests_.empty() && n_stream_calls_ == 0;
    });

    // Keep the registry locked so close cannot free a handle during preemption.
    for (auto * s : streams_) {
        chat_route_adapter::stream_preempt(s);
    }
    streams_.clear();
}

size_t inflight_registry::stream_call_count() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return n_stream_calls_;
}

size_t inflight_registry::stream_count() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return streams_.size();
}

size_t inflight_registry::request_count() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return requests_.size();
}

} // namespace llama_engine
