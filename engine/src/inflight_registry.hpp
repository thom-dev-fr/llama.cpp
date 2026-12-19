#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <set>

namespace llama_engine {

// Cancellation flag observed by an in-flight non-stream chat completion.
// Lives in the **Inflight Registry** module because that's the module that
// tracks its presence; the **Chat Route Adapter** wires the flag into the
// synthetic `server_http_req::should_stop` callback but does not own it.
struct active_request {
    std::atomic<bool> cancelled{false};
};

// Forward declaration. The full type lives in chat_route_adapter.hpp because
// only the adapter peers inside its fields; the registry treats it as opaque.
struct stream_handle;

// Tracks requests and caller-owned streams until their last access to the server.
class inflight_registry {
public:
    inflight_registry()  = default;
    ~inflight_registry() = default;

    inflight_registry(const inflight_registry &)             = delete;
    inflight_registry & operator=(const inflight_registry &) = delete;

    // Release the response before removing a stream. Only then can the caller free it.
    void add_stream(stream_handle * s);
    void remove_stream(stream_handle * s);

    // Request tracking — RAII. The returned guard removes `r` from the
    // registry and notifies the drain CV on destruction.
    class request_guard {
    public:
        request_guard() noexcept = default;
        ~request_guard();
        request_guard(request_guard && other) noexcept;
        request_guard & operator=(request_guard && other) noexcept;
        request_guard(const request_guard &)             = delete;
        request_guard & operator=(const request_guard &) = delete;

    private:
        friend class inflight_registry;
        request_guard(inflight_registry * registry, active_request * req) noexcept
            : registry_(registry), req_(req) {}

        inflight_registry * registry_ = nullptr;
        active_request    * req_      = nullptr;
    };
    request_guard track_request(active_request * r);

    // RAII: a stream call that runs upstream route code (opening a stream).
    // `wait_upstream_idle()` waits for it, like for a tracked request.
    class stream_call_guard {
    public:
        stream_call_guard() noexcept = default;
        ~stream_call_guard();
        stream_call_guard(stream_call_guard && other) noexcept;
        stream_call_guard & operator=(stream_call_guard && other) noexcept;
        stream_call_guard(const stream_call_guard &)             = delete;
        stream_call_guard & operator=(const stream_call_guard &) = delete;

    private:
        friend class inflight_registry;
        explicit stream_call_guard(inflight_registry * registry) noexcept : registry_(registry) {}

        inflight_registry * registry_ = nullptr;
    };
    stream_call_guard track_stream_call();

    // Signal cancellation before terminate(), then release readers after the loop stops.
    void cancel_all();
    void wait_upstream_idle();

    // Snapshot accessors for tests / diagnostics.
    size_t stream_count()  const;
    size_t request_count() const;
    size_t stream_call_count() const;

private:
    void erase_request_(active_request * r);
    void end_stream_call_();

    mutable std::mutex         mtx_;
    std::condition_variable    cv_drain_;
    std::set<stream_handle *>  streams_;
    std::set<active_request *> requests_;
    size_t                     n_stream_calls_ = 0;
};

} // namespace llama_engine
