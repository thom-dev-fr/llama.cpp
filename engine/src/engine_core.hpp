#pragma once

#include "llama_engine.h"

#include "chat_route_adapter.hpp"
#include "engine_lifecycle.hpp"
#include "inflight_registry.hpp"
#include "json.h"
#include "realtime_session.hpp"
#include "server-context.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace llama_engine {

// Top-level orchestrator. Holds exactly one server_context at a time, drives
// the main loop on a dedicated thread, translates between the public C config
// and internal common_params, and dispatches chat completion requests through
// upstream server_routes.
class engine_core {
public:
    engine_core() = default;
    ~engine_core();

    engine_core(const engine_core &)             = delete;
    engine_core & operator=(const engine_core &) = delete;

    // Lifecycle
    llama_engine_status load(const llama_engine_config & cfg);
    llama_engine_status unload();
    llama_engine_status pause();
    llama_engine_status resume();

    llama_engine_state state() const;

    // Returns true iff Multi-Token Prediction speculative decoding is wired
    // up against the currently loaded model. False when not loaded, or when
    // load_model() did not enable a DRAFT_MTP speculative type.
    bool is_mtp_active() const;

    // Copy of the capabilities snapshot taken after the last successful load.
    // NOT_LOADED unless READY; never loads or resumes the model.
    llama_engine_status get_capabilities(std::string & out_json);

    const char * last_error();

    static void set_log_verbosity(int verbosity);

    // one-time ggml/llama backend init, shared with the handle-less helpers
    static void ensure_backend_initialized();

    // Tokenization
    llama_engine_status tokenize(const std::string & text, bool add_special,
                                 std::vector<int32_t> & out);
    llama_engine_status detokenize(const std::vector<int32_t> & tokens,
                                   std::string & out);
    llama_engine_status count_chat_tokens(const std::string & request_json,
                                          std::string & out_json);

    // Inference
    llama_engine_status chat_completion(const std::string & request_json,
                                        std::string & out_json);
    llama_engine_status chat_completion_stream(const std::string & request_json,
                                               stream_handle ** out_stream);
    llama_engine_status stream_next(stream_handle * stream,
                                    std::string & out_chunk, bool & out_done);
    void                stream_cancel(stream_handle * stream);
    void                stream_close(stream_handle * stream);

    // Speech generation through /tts, exclusive with a realtime session like
    // chat completions. `out_pcm` holds F32 LE samples in `out_format`.
    llama_engine_status speech(const std::string & request_json,
                               std::string & out_pcm, pcm_format & out_format);
    // the chunks of stream_next() are F32 LE samples in the format of the stream content type
    llama_engine_status speech_stream(const std::string & request_json,
                                      stream_handle ** out_stream);

    // Realtime session over ws_realtime. One at a time, and exclusive with
    // chat completions (LLAMA_ENGINE_ERR_BUSY). `config_json` may be empty.
    llama_engine_status realtime_open(const std::string & config_json,
                                      std::shared_ptr<realtime_session> & out);

private:
    struct awake_guard {
        server_queue * queue = nullptr;

        awake_guard() = default;
        awake_guard(const awake_guard &) = delete;
        awake_guard & operator=(const awake_guard &) = delete;
        ~awake_guard();
        void acquire(server_context & ctx, const common_params & params);
    };

    struct admitted_request {
        inflight_registry::request_guard guard;
        awake_guard awake;
        std::shared_ptr<server_routes> routes;
    };

    struct admitted_stream {
        inflight_registry::stream_call_guard guard;
        awake_guard awake;
        std::shared_ptr<server_routes> routes;
        std::unique_ptr<stream_handle> handle;
    };

    // `uses_slot` requests are refused while a realtime session is open
    llama_engine_status admit_request_locked(std::unique_lock<std::mutex> & lock,
                                             active_request & req,
                                             bool uses_slot,
                                             admitted_request & out);
    llama_engine_status admit_stream_locked(std::unique_lock<std::mutex> & lock,
                                            std::unique_ptr<stream_handle> handle,
                                            admitted_stream & out);

    llama_engine_status load_locked(const llama_engine_config & cfg,
                                    std::unique_lock<std::mutex> & lock);
    // `from_resume == true` makes the entry transient state RESUMING instead
    // of LOADING, so observers can distinguish a fresh load from a
    // pause-recovery reload. Cancellation/preemption semantics are otherwise
    // identical.
    llama_engine_status load_from_params_locked(std::unique_lock<std::mutex> & lock,
                                                bool from_resume);
    // `reason` goes in the session_terminated error of the open realtime sessions
    void                teardown_locked(std::unique_lock<std::mutex> & lock, const char * reason);

    // resumes a paused engine and checks it is ready; `uses_slot` also waits for a
    // closed realtime session (the lock is released meanwhile) and refuses an open one
    llama_engine_status admit_ready_locked(std::unique_lock<std::mutex> & lock, bool uses_slot);

    void                set_error(std::string msg);

    mutable std::mutex      mtx;

    engine_lifecycle  lifecycle;
    inflight_registry registry;
    std::mutex error_mtx;
    std::map<std::thread::id, std::string> errors;

    std::optional<common_params>           last_params;
    std::unique_ptr<server_context>        ctx;
    std::shared_ptr<server_routes>         routes;
    std::thread                            loop_thread;
    std::unique_ptr<server_context_meta>   meta;
    common_json                            caps_json;
    bool                                   mtp_active = false;
    // the realtime session, its worker may still use ctx: joined before ctx goes
    std::shared_ptr<realtime_session>      realtime;

    static std::once_flag     backend_once;
};

} // namespace llama_engine
