#include "engine_core.hpp"

#include "params_translator.hpp"
#include "runtime_caps.hpp"

#include "common.h"
#include "log.h"
#include "llama.h"
#include "ggml-backend.h"

#include <algorithm>
#include <functional>
#include <stdexcept>
#include <utility>

namespace llama_engine {

std::once_flag   engine_core::backend_once;

void engine_core::set_log_verbosity(int level) {
    common_log_set_verbosity_thold(level);
}

void engine_core::ensure_backend_initialized() {
    std::call_once(backend_once, []() {
        llama_log_set(common_log_default_callback, nullptr);
        ggml_backend_load_all();
        llama_backend_init();
    });
}

engine_core::~engine_core() {
    std::unique_lock<std::mutex> lock(mtx);
    if (lifecycle.state() != LLAMA_ENGINE_STATE_UNLOADED) {
        teardown_locked(lock, "engine destroyed");
    }
}

void engine_core::set_error(std::string msg) {
    std::lock_guard<std::mutex> lock(error_mtx);
    errors[std::this_thread::get_id()] = std::move(msg);
}

llama_engine_state engine_core::state() const {
    return lifecycle.state();
}

bool engine_core::is_mtp_active() const {
    std::lock_guard<std::mutex> lock(mtx);
    return lifecycle.state() == LLAMA_ENGINE_STATE_READY && mtp_active;
}

// The server can discard a draft context after loading it. Only the slots know if it is in use.
static bool slots_can_speculate(server_context & ctx) {
    auto reader = ctx.get_response_reader();
    server_task task(SERVER_TASK_TYPE_SLOT_GET);
    task.id = reader.get_new_id();
    reader.post_task(std::move(task));
    auto result = reader.next([] { return false; });
    const auto * slots = dynamic_cast<const server_task_result_slots *>(result.get());
    return slots && !slots->slots_data.empty() && slots->slots_data.at(0).value("speculative", false);
}

llama_engine_status engine_core::get_capabilities(std::string & out_json) {
    std::lock_guard<std::mutex> lock(mtx);
    out_json.clear();
    if (lifecycle.state() != LLAMA_ENGINE_STATE_READY || caps_json.empty()) {
        set_error("engine not ready");
        return LLAMA_ENGINE_ERR_NOT_LOADED;
    }
    auto doc = caps_json;
    if (doc.at("moe_cached_layers").get<size_t>() > 0) {
        awake_guard awake;
        auto & queue = ctx->get_response_reader().queue_tasks;
        if (queue.try_acquire_inflight()) {
            awake.queue = &queue;
            const auto stats = llama_get_moe_cache_stats(ctx->get_llama_context());
            if (stats.layers > 0) {
                doc["moe_cache_stats"] = runtime_caps::moe_cache_section(stats);
            }
        }
    }
    out_json = doc.dump();
    return LLAMA_ENGINE_OK;
}

const char * engine_core::last_error() {
    std::lock_guard<std::mutex> lock(error_mtx);
    auto it = errors.find(std::this_thread::get_id());
    return it == errors.end() || it->second.empty() ? nullptr : it->second.c_str();
}

llama_engine_status engine_core::load(const llama_engine_config & cfg) {
    std::unique_lock<std::mutex> lock(mtx);
    return load_locked(cfg, lock);
}

llama_engine_status engine_core::load_locked(const llama_engine_config & cfg,
                                             std::unique_lock<std::mutex> & lock)
{
    if (!lifecycle.can_start_load()) {
        set_error("engine already loaded or busy");
        return LLAMA_ENGINE_ERR_ALREADY_LOADED;
    }

    try {
        last_params = params_translator::translate(cfg);
    } catch (const std::exception & e) {
        set_error(std::string("invalid config: ") + e.what());
        return LLAMA_ENGINE_ERR_INVALID_ARG;
    }

    return load_from_params_locked(lock, /*from_resume=*/false);
}

llama_engine_status engine_core::load_from_params_locked(std::unique_lock<std::mutex> & lock,
                                                         bool from_resume)
{
    if (!last_params.has_value()) {
        set_error("no cached params for load_from_params");
        return LLAMA_ENGINE_ERR_INTERNAL;
    }

    lifecycle.enter_loading(from_resume);
    set_error({});

    ensure_backend_initialized();

    auto new_ctx = std::make_unique<server_context>();
    lifecycle.watch_load(*new_ctx);
    auto new_routes = std::make_shared<server_routes>(*last_params, *new_ctx);

    // Drop the lock during load_model(); it synchronously initialises the
    // model and can take seconds. Only pause() is allowed to alter Engine
    // Lifecycle while we are here: it posts load preemption and waits on
    // the lifecycle CV (via wait_until_pause_resolved).
    lock.unlock();

    bool load_ok = false;
    std::string err;
    try {
        load_ok = new_ctx->load_model(*last_params);
    } catch (const std::exception & e) {
        err = e.what();
    } catch (...) {
        err = "unknown exception while loading model";
    }

    // load_model copies its temporary progress callback and context pointers back to params.
    last_params->load_progress_callback           = nullptr;
    last_params->load_progress_callback_user_data = nullptr;
    last_params->speculative.draft.ctx_tgt       = nullptr;
    last_params->speculative.draft.ctx_dft       = nullptr;

    lock.lock();

    const bool pause_won = lifecycle.consume_pause_preemption();
    lifecycle.clear_load_preemption();

    if (!load_ok) {
        if (pause_won) {
            // Load was aborted because pause() asked us to. Transition to
            // PAUSED and keep last_params so a later resume() can retry.
            set_error("load cancelled by pause()");
            lifecycle.cancel_to_paused();
            return LLAMA_ENGINE_ERR_CANCELLED;
        }
        set_error(err.empty() ? "failed to load model" : err);
        lifecycle.fail_load();
        return LLAMA_ENGINE_ERR_LOAD_FAILED;
    }

    // Load succeeded — wire the runtime.
    ctx    = std::move(new_ctx);
    routes = std::move(new_routes);
    meta   = std::make_unique<server_context_meta>(ctx->get_meta());
    // get_meta() is not thread-safe: take the snapshot before the loop starts
    {
        runtime_caps::runtime_flags flags;
        flags.moe               = llama_get_moe_cache_stats(ctx->get_llama_context());
        flags.has_mtmd          = meta->has_mtmd;
        flags.inp_image         = meta->has_inp_image;
        flags.inp_audio         = meta->has_inp_audio;
        flags.inp_video         = meta->has_inp_video;
        flags.cap_chat          = meta->has_cap_chat;
        flags.cap_tts           = meta->has_cap_tts;
        flags.audio_stream      = meta->has_audio_stream;
        flags.audio_duplex      = meta->has_audio_duplex;
        flags.audio_gen_spk_ref = meta->has_audio_gen_spk_ref;
        flags.output_modalities = meta->model_output_modalities;
        flags.voices            = meta->tts_voices;
        caps_json = runtime_caps::runtime_document(runtime_caps::chat_template_section(
            meta->chat_template_caps, !last_params->chat_template.empty()), flags);
    }
    routes->update_meta(*ctx);

    // pause() may have arrived during the gap between load_model() returning
    // success and loop_thread spawning. If so, tear down what we just wired.
    if (pause_won) {
        lifecycle.enter_pausing();
        teardown_locked(lock, "engine paused");
        set_error("load preempted by pause()");
        lifecycle.enter_paused();
        return LLAMA_ENGINE_ERR_CANCELLED;
    }

    const auto & types = last_params->speculative.types;
    const bool mtp = std::find(types.begin(), types.end(), COMMON_SPECULATIVE_TYPE_DRAFT_MTP) != types.end();
    awake_guard awake;
    if (mtp) {
        awake.acquire(*ctx, *last_params);
    }
    loop_thread = std::thread([this]() { ctx->start_loop(); });
    mtp_active = mtp && slots_can_speculate(*ctx);

    lifecycle.complete_load_success();
    return LLAMA_ENGINE_OK;
}

void engine_core::teardown_locked(std::unique_lock<std::mutex> & lock, const char * reason) {
    registry.cancel_all();
    auto session = std::move(realtime);
    lock.unlock();
    // no deadline here: a realtime worker uses ctx until it returns
    if (session) {
        session->terminate(reason);
    }
    lock.lock();

    if (ctx) {
        // also wakes the upstream readers still waiting for a result, with an error
        ctx->terminate();
        lock.unlock();
        // start_loop() keeps a terminate() sent before it runs, one call is enough
        if (loop_thread.joinable()) {
            loop_thread.join();
        }
        // Release all response readers before their queues.
        registry.wait_upstream_idle();
        lock.lock();
        routes.reset();
        meta.reset();
        caps_json.clear();
        ctx.reset();
    }
}

llama_engine_status engine_core::unload() {
    std::unique_lock<std::mutex> lock(mtx);
    auto s = lifecycle.state();
    if (s == LLAMA_ENGINE_STATE_UNLOADED) {
        return LLAMA_ENGINE_OK;
    }
    if (s == LLAMA_ENGINE_STATE_LOADING || s == LLAMA_ENGINE_STATE_UNLOADING ||
        s == LLAMA_ENGINE_STATE_PAUSING || s == LLAMA_ENGINE_STATE_RESUMING) {
        set_error("engine is busy");
        return LLAMA_ENGINE_ERR_INTERNAL;
    }
    lifecycle.enter_unloading();
    teardown_locked(lock, "engine unloaded");
    last_params.reset();
    lifecycle.enter_unloaded();
    return LLAMA_ENGINE_OK;
}

llama_engine_status engine_core::pause() {
    std::unique_lock<std::mutex> lock(mtx);
    auto s = lifecycle.state();

    if (s == LLAMA_ENGINE_STATE_PAUSED) {
        return LLAMA_ENGINE_OK;
    }

    if (s == LLAMA_ENGINE_STATE_PAUSING) {
        // Another pause() is already tearing down. Wait for it to finish.
        lifecycle.wait_until_pause_resolved(lock);
        return LLAMA_ENGINE_OK;
    }

    if (s == LLAMA_ENGINE_STATE_LOADING || s == LLAMA_ENGINE_STATE_RESUMING) {
        // Preempt an in-flight load (initial load or resume()). Signal the
        // server load callback to abort and wait until the loading thread
        // flips state to a terminal value.
        lifecycle.request_pause_preemption();
        lifecycle.wait_until_pause_resolved(lock);
        auto resolved = lifecycle.state();
        if (resolved == LLAMA_ENGINE_STATE_PAUSED) {
            return LLAMA_ENGINE_OK;
        }
        if (resolved == LLAMA_ENGINE_STATE_READY) {
            // Extremely narrow race: the load finished on a progress-poll
            // boundary before our cancel flag could be observed and the
            // post-load pause_requested check also missed it. Fall through
            // to the READY branch below with the lock still held.
            s = resolved;
        } else {
            set_error("pause() preempted a load that then failed");
            return LLAMA_ENGINE_ERR_NOT_LOADED;
        }
    }

    if (s != LLAMA_ENGINE_STATE_READY) {
        set_error("pause() requires READY, LOADING, RESUMING, PAUSING or PAUSED state");
        return LLAMA_ENGINE_ERR_NOT_LOADED;
    }

    lifecycle.enter_pausing();
    teardown_locked(lock, "engine paused");
    // last_params intentionally retained for resume().
    lifecycle.enter_paused();
    return LLAMA_ENGINE_OK;
}

llama_engine_status engine_core::resume() {
    std::unique_lock<std::mutex> lock(mtx);
    auto s = lifecycle.state();
    if (s == LLAMA_ENGINE_STATE_READY) {
        return LLAMA_ENGINE_OK;
    }
    if (s != LLAMA_ENGINE_STATE_PAUSED) {
        set_error("resume() requires PAUSED state");
        return LLAMA_ENGINE_ERR_NOT_LOADED;
    }
    return load_from_params_locked(lock, /*from_resume=*/true);
}

void engine_core::awake_guard::acquire(server_context & ctx, const common_params & params) {
    if (params.sleep_idle_seconds >= 0) {
        // Pin the model before admission releases mtx. A sleeping queue cannot wake after terminate().
        queue = &ctx.get_response_reader().queue_tasks;
        queue->wait_until_no_sleep();
    }
}

engine_core::awake_guard::~awake_guard() {
    if (queue) {
        queue->release_inflight();
    }
}

llama_engine_status engine_core::tokenize(const std::string & text, bool add_special,
                                          std::vector<int32_t> & out)
{
    std::unique_lock<std::mutex> lock(mtx);
    auto st = admit_ready_locked(lock, /*uses_slot=*/false);
    if (st != LLAMA_ENGINE_OK) return st;

    awake_guard awake;
    awake.acquire(*ctx, *last_params);
    const auto * vocab = llama_model_get_vocab(llama_get_model(ctx->get_llama_context()));
    try {
        auto tokens = common_tokenize(vocab, text, add_special, /*parse_special=*/true);
        out.assign(tokens.begin(), tokens.end());
    } catch (const std::exception & e) {
        set_error(e.what());
        return LLAMA_ENGINE_ERR_INTERNAL;
    }
    return LLAMA_ENGINE_OK;
}

llama_engine_status engine_core::detokenize(const std::vector<int32_t> & tokens,
                                            std::string & out)
{
    std::unique_lock<std::mutex> lock(mtx);
    auto st = admit_ready_locked(lock, /*uses_slot=*/false);
    if (st != LLAMA_ENGINE_OK) return st;

    awake_guard awake;
    awake.acquire(*ctx, *last_params);
    const auto * vocab = llama_model_get_vocab(llama_get_model(ctx->get_llama_context()));
    try {
        std::vector<llama_token> toks(tokens.begin(), tokens.end());
        out = common_detokenize(vocab, toks, /*special=*/true);
    } catch (const std::runtime_error & e) {
        // common_detokenize throws it when the text is larger than INT32_MAX bytes
        set_error(e.what());
        return LLAMA_ENGINE_ERR_INVALID_ARG;
    } catch (const std::exception & e) {
        set_error(e.what());
        return LLAMA_ENGINE_ERR_INTERNAL;
    }
    return LLAMA_ENGINE_OK;
}

llama_engine_status engine_core::admit_ready_locked(std::unique_lock<std::mutex> & lock, bool uses_slot) {
    // a closed session holds the slot until its worker returns, within one polling interval of its result loop
    if (uses_slot && realtime && !realtime->is_open()) {
        auto closing = realtime;
        lock.unlock();
        closing->join();
        lock.lock();
        if (realtime == closing) {
            realtime.reset();
        }
    }
    if (lifecycle.state() == LLAMA_ENGINE_STATE_PAUSED) {
        auto st = load_from_params_locked(lock, /*from_resume=*/true);
        if (st != LLAMA_ENGINE_OK) return st;
    }
    if (lifecycle.state() != LLAMA_ENGINE_STATE_READY || !routes) {
        set_error("engine not loaded");
        return LLAMA_ENGINE_ERR_NOT_LOADED;
    }
    if (uses_slot && realtime) {
        set_error("a realtime session is open");
        return LLAMA_ENGINE_ERR_BUSY;
    }
    return LLAMA_ENGINE_OK;
}

llama_engine_status engine_core::admit_request_locked(std::unique_lock<std::mutex> & lock,
                                                       active_request & req,
                                                       bool uses_slot,
                                                       admitted_request & out)
{
    auto st = admit_ready_locked(lock, uses_slot);
    if (st != LLAMA_ENGINE_OK) return st;

    out.awake.acquire(*ctx, *last_params);
    out.routes = routes;
    out.guard = registry.track_request(&req);
    return LLAMA_ENGINE_OK;
}

llama_engine_status engine_core::admit_stream_locked(std::unique_lock<std::mutex> & lock,
                                                     std::unique_ptr<stream_handle> handle,
                                                     admitted_stream & out)
{
    auto st = admit_ready_locked(lock, /*uses_slot=*/true);
    if (st != LLAMA_ENGINE_OK) return st;

    out.awake.acquire(*ctx, *last_params);
    out.routes = routes;
    out.guard = registry.track_stream_call();
    registry.add_stream(handle.get());
    out.handle = std::move(handle);
    return LLAMA_ENGINE_OK;
}

llama_engine_status engine_core::chat_completion(const std::string & request_json,
                                                 std::string & out_json)
{
    out_json.clear();

    active_request req_state;
    admitted_request admission;

    {
        std::unique_lock<std::mutex> lock(mtx);
        auto st = admit_request_locked(lock, req_state, /*uses_slot=*/true, admission);
        if (st != LLAMA_ENGINE_OK) return st;
    }

    return chat_route_adapter::chat_completion(
        admission.routes,
        request_json,
        req_state,
        out_json,
        [this](std::string msg) { set_error(std::move(msg)); });
}

llama_engine_status engine_core::count_chat_tokens(const std::string & request_json,
                                                   std::string & out_json)
{
    out_json.clear();

    active_request req_state;
    admitted_request admission;

    {
        std::unique_lock<std::mutex> lock(mtx);
        auto st = admit_request_locked(lock, req_state, /*uses_slot=*/false, admission);
        if (st != LLAMA_ENGINE_OK) return st;
    }

    return chat_route_adapter::count_chat_tokens(
        admission.routes,
        request_json,
        req_state,
        out_json,
        [this](std::string msg) { set_error(std::move(msg)); });
}

llama_engine_status engine_core::chat_completion_stream(const std::string & request_json,
                                                        stream_handle ** out_stream)
{
    *out_stream = nullptr;

    admitted_stream admission;
    {
        std::unique_lock<std::mutex> lock(mtx);
        auto st = admit_stream_locked(lock, chat_route_adapter::make_stream_handle(request_json), admission);
        if (st != LLAMA_ENGINE_OK) return st;
    }

    return chat_route_adapter::open_registered_stream(
        admission.routes,
        registry,
        std::move(admission.handle),
        out_stream,
        [this](std::string msg) { set_error(std::move(msg)); });
}

llama_engine_status engine_core::speech(const std::string & request_json,
                                        std::string & out_pcm, pcm_format & out_format)
{
    out_pcm.clear();
    out_format = {};

    active_request req_state;
    admitted_request admission;

    {
        std::unique_lock<std::mutex> lock(mtx);
        auto st = admit_request_locked(lock, req_state, /*uses_slot=*/true, admission);
        if (st != LLAMA_ENGINE_OK) return st;
    }

    return chat_route_adapter::speech(
        admission.routes,
        request_json,
        req_state,
        out_pcm,
        out_format,
        [this](std::string msg) { set_error(std::move(msg)); });
}

llama_engine_status engine_core::speech_stream(const std::string & request_json,
                                               stream_handle ** out_stream)
{
    *out_stream = nullptr;

    std::string error;
    auto handle = chat_route_adapter::make_speech_stream_handle(request_json, error);
    if (!handle) {
        set_error(error);
        return LLAMA_ENGINE_ERR_INVALID_REQUEST;
    }

    admitted_stream admission;
    {
        std::unique_lock<std::mutex> lock(mtx);
        auto st = admit_stream_locked(lock, std::move(handle), admission);
        if (st != LLAMA_ENGINE_OK) return st;
    }

    return chat_route_adapter::open_registered_speech_stream(
        admission.routes,
        registry,
        std::move(admission.handle),
        out_stream,
        [this](std::string msg) { set_error(std::move(msg)); });
}

llama_engine_status engine_core::stream_next(stream_handle * s,
                                             std::string & out_chunk, bool & out_done)
{
    return chat_route_adapter::stream_next(
        s,
        out_chunk,
        out_done,
        [this](std::string msg) { set_error(std::move(msg)); });
}

void engine_core::stream_cancel(stream_handle * s) {
    chat_route_adapter::stream_cancel(s);
}

void engine_core::stream_close(stream_handle * s) {
    if (s == nullptr) return;
    chat_route_adapter::stream_preempt(s);
    registry.remove_stream(s);
    delete s;
}

llama_engine_status engine_core::realtime_open(const std::string & config_json,
                                               std::shared_ptr<realtime_session> & out)
{
    out.reset();

    std::string intent;
    if (!config_json.empty()) {
        const auto cfg = common_json::parse_no_throw(config_json);
        if (!cfg.is_object()) {
            std::lock_guard<std::mutex> lock(mtx);
            set_error("realtime config must be a JSON object");
            return LLAMA_ENGINE_ERR_INVALID_ARG;
        }
        for (const auto & [key, value] : cfg.items()) {
            if (key != "intent" || !value.is_string() || value.get<std::string>() != "transcription") {
                std::lock_guard<std::mutex> lock(mtx);
                set_error("realtime config: unknown key or value: " + key);
                return LLAMA_ENGINE_ERR_INVALID_ARG;
            }
            intent = value.get<std::string>();
        }
    }

    std::unique_lock<std::mutex> lock(mtx);
    auto st = admit_ready_locked(lock, /*uses_slot=*/true);
    if (st != LLAMA_ENGINE_OK) return st;
    // ws_realtime holds create_response() for the whole session: the idle sleep
    // waits for it to close, and a sleeping server wakes up when it opens
    if (!meta->has_audio_stream) {
        set_error("the loaded model does not support realtime sessions");
        return LLAMA_ENGINE_ERR_INVALID_REQUEST;
    }
    if (registry.stream_count() + registry.request_count() > 0) {
        set_error("a chat completion is in progress");
        return LLAMA_ENGINE_ERR_BUSY;
    }

    auto session_routes = routes;
    try {
        out = realtime_session::start(
            [session_routes](const server_http_req & req, server_http_context::ws_conn & conn) {
                session_routes->ws_realtime(req, conn);
            }, intent);
    } catch (const std::exception & e) {
        set_error(std::string("failed to start the realtime session: ") + e.what());
        return LLAMA_ENGINE_ERR_INTERNAL;
    }
    realtime = out;
    return LLAMA_ENGINE_OK;
}

} // namespace llama_engine
