#include "test_util.hpp"

#include "inflight_registry.hpp"
#include "chat_route_adapter.hpp"  // for the full stream_handle definition

#include <atomic>
#include <thread>

using llama_engine::active_request;
using llama_engine::inflight_registry;
using llama_engine::stream_handle;

static void test_request_guard_unregisters_on_scope_exit() {
    CASE("track_request RAII guard unregisters on scope exit");
    inflight_registry registry;
    active_request req;
    EXPECT_EQ(registry.request_count(), (size_t) 0);

    {
        auto guard = registry.track_request(&req);
        EXPECT_EQ(registry.request_count(), (size_t) 1);
    }
    EXPECT_EQ(registry.request_count(), (size_t) 0);
}

static void test_track_request_null_is_noop() {
    CASE("track_request with null pointer is a no-op");
    inflight_registry registry;
    {
        auto guard = registry.track_request(nullptr);
        EXPECT_EQ(registry.request_count(), (size_t) 0);
    }
    EXPECT_EQ(registry.request_count(), (size_t) 0);
}

static void test_request_guard_move() {
    CASE("request_guard is movable; only the alive guard unregisters");
    inflight_registry registry;
    active_request req;

    {
        auto a = registry.track_request(&req);
        EXPECT_EQ(registry.request_count(), (size_t) 1);
        auto b = std::move(a);
        EXPECT_EQ(registry.request_count(), (size_t) 1);
        // a is now disarmed; only b unregisters at scope exit.
    }
    EXPECT_EQ(registry.request_count(), (size_t) 0);
}

static void test_add_remove_stream() {
    CASE("add_stream / remove_stream are idempotent");
    inflight_registry registry;
    stream_handle s;
    EXPECT_EQ(registry.stream_count(), (size_t) 0);

    registry.add_stream(&s);
    EXPECT_EQ(registry.stream_count(), (size_t) 1);
    registry.add_stream(&s);  // idempotent
    EXPECT_EQ(registry.stream_count(), (size_t) 1);

    registry.remove_stream(&s);
    EXPECT_EQ(registry.stream_count(), (size_t) 0);
    registry.remove_stream(&s);  // idempotent
    EXPECT_EQ(registry.stream_count(), (size_t) 0);
}

static void test_cancel_keeps_handles_until_readers_stop() {
    CASE("cancel detaches responses without waiting for the caller to close the handles");
    inflight_registry registry;
    stream_handle s1, s2;
    s1.response = std::make_unique<server_http_res>();
    s2.response = std::make_unique<server_http_res>();
    registry.add_stream(&s1);
    registry.add_stream(&s2);

    registry.cancel_all();
    EXPECT(s1.cancelled && s2.cancelled);
    EXPECT(s1.response && s2.response);
    registry.wait_upstream_idle();
    EXPECT(!s1.response && !s2.response);
    EXPECT_EQ(registry.stream_count(), (size_t) 0);
    registry.remove_stream(&s1);
    registry.remove_stream(&s2);
}

static void test_cancel_keeps_active_requests() {
    CASE("cancel marks requests until their guards are released");
    inflight_registry registry;
    active_request r1, r2;
    auto g1 = registry.track_request(&r1);
    auto g2 = registry.track_request(&r2);
    registry.cancel_all();
    EXPECT(r1.cancelled && r2.cancelled);
    EXPECT_EQ(registry.request_count(), (size_t) 2);
}

static void test_stream_call_guard_counts() {
    CASE("stream_call_guard counts the stream calls, move keeps one count");
    inflight_registry registry;
    {
        auto g1 = registry.track_stream_call();
        EXPECT_EQ(registry.stream_call_count(), (size_t) 1);
        auto g2 = std::move(g1);
        EXPECT_EQ(registry.stream_call_count(), (size_t) 1);
        g1 = registry.track_stream_call();
        EXPECT_EQ(registry.stream_call_count(), (size_t) 2);
    }
    EXPECT_EQ(registry.stream_call_count(), (size_t) 0);
}

static void test_wait_upstream_idle_waits_for_calls() {
    CASE("wait_upstream_idle waits for the tracked requests and stream calls");
    inflight_registry registry;
    active_request r;
    auto g_req  = registry.track_request(&r);
    auto g_call = registry.track_stream_call();

    std::atomic<bool> released{false};
    std::thread releaser([&]() {
        g_req = inflight_registry::request_guard{};
        released.store(true);
        g_call = inflight_registry::stream_call_guard{};
    });

    registry.wait_upstream_idle();
    EXPECT_EQ(released.load(), true);
    EXPECT_EQ(registry.request_count(), (size_t) 0);
    EXPECT_EQ(registry.stream_call_count(), (size_t) 0);
    releaser.join();
}

void run_inflight_registry_tests() {
    std::fprintf(stderr, "InflightRegistry:\n");
    test_request_guard_unregisters_on_scope_exit();
    test_track_request_null_is_noop();
    test_request_guard_move();
    test_add_remove_stream();
    test_cancel_keeps_handles_until_readers_stop();
    test_cancel_keeps_active_requests();
    test_stream_call_guard_counts();
    test_wait_upstream_idle_waits_for_calls();
}
