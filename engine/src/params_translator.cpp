#include "params_translator.hpp"

#include "llama.h"
#include "log.h"

#include <stdexcept>
#include <thread>

namespace llama_engine {

using json = common_json;

ggml_type params_translator::map_kv_cache_type(llama_engine_kv_type t) {
    switch (t) {
        case LLAMA_ENGINE_KV_F32:    return GGML_TYPE_F32;
        case LLAMA_ENGINE_KV_F16:    return GGML_TYPE_F16;
        case LLAMA_ENGINE_KV_BF16:   return GGML_TYPE_BF16;
        case LLAMA_ENGINE_KV_Q8_0:   return GGML_TYPE_Q8_0;
        case LLAMA_ENGINE_KV_Q4_0:   return GGML_TYPE_Q4_0;
        case LLAMA_ENGINE_KV_Q5_0:   return GGML_TYPE_Q5_0;
        case LLAMA_ENGINE_KV_IQ4_NL: return GGML_TYPE_IQ4_NL;
    }
    throw std::invalid_argument("unknown kv_cache_type");
}

void params_translator::apply_extra_json(common_params & params, const json & extra) {
    if (extra.is_null()) {
        return;
    }
    if (!extra.is_object()) {
        throw std::invalid_argument("extra_json must be a JSON object");
    }

    // The escape hatch: these are consumed here as overrides on top of the
    // typed config. Only the keys below are recognised; unknown keys are
    // ignored by design to stay forward-compatible with upstream param
    // additions without failing the caller.
    if (extra.contains("n_batch"))                    params.n_batch                      = extra.at("n_batch").get<int32_t>();
    if (extra.contains("n_ubatch"))                   params.n_ubatch                     = extra.at("n_ubatch").get<int32_t>();
    if (extra.contains("n_keep"))                     params.n_keep                       = extra.at("n_keep").get<int32_t>();
    if (extra.contains("n_chunks"))                   params.n_chunks                     = extra.at("n_chunks").get<int32_t>();
    if (extra.contains("n_predict"))                  params.n_predict                    = extra.at("n_predict").get<int32_t>();
    if (extra.contains("grp_attn_n"))                 params.grp_attn_n                   = extra.at("grp_attn_n").get<int32_t>();
    if (extra.contains("grp_attn_w"))                 params.grp_attn_w                   = extra.at("grp_attn_w").get<int32_t>();
    if (extra.contains("rope_freq_base"))             params.rope_freq_base               = extra.at("rope_freq_base").get<float>();
    if (extra.contains("rope_freq_scale"))            params.rope_freq_scale              = extra.at("rope_freq_scale").get<float>();
    if (extra.contains("yarn_ext_factor"))            params.yarn_ext_factor              = extra.at("yarn_ext_factor").get<float>();
    if (extra.contains("yarn_attn_factor"))           params.yarn_attn_factor             = extra.at("yarn_attn_factor").get<float>();
    if (extra.contains("yarn_beta_fast"))             params.yarn_beta_fast               = extra.at("yarn_beta_fast").get<float>();
    if (extra.contains("yarn_beta_slow"))             params.yarn_beta_slow               = extra.at("yarn_beta_slow").get<float>();
    if (extra.contains("yarn_orig_ctx"))              params.yarn_orig_ctx                = extra.at("yarn_orig_ctx").get<int32_t>();
    if (extra.contains("slot_prompt_similarity"))     params.slot_prompt_similarity       = extra.at("slot_prompt_similarity").get<float>();
    if (extra.contains("cache_prompt"))               params.cache_prompt                 = extra.at("cache_prompt").get<bool>();
    if (extra.contains("cache_ram_mib"))              params.cache_ram_mib                = extra.at("cache_ram_mib").get<int32_t>();
    if (extra.contains("cache_idle_slots"))           params.cache_idle_slots             = extra.at("cache_idle_slots").get<bool>();
    if (extra.contains("kv_unified"))                 params.kv_unified                   = extra.at("kv_unified").get<bool>();
    if (extra.contains("cont_batching"))              params.cont_batching                = extra.at("cont_batching").get<bool>();
    if (extra.contains("use_jinja"))                  params.use_jinja                    = extra.at("use_jinja").get<bool>();
    if (extra.contains("swa_full"))                   params.swa_full                     = extra.at("swa_full").get<bool>();
    if (extra.contains("warmup"))                     params.warmup                       = extra.at("warmup").get<bool>();
    // false loads the typed config as is, like -fit off: no context or layer change at load time
    if (extra.contains("fit_params"))                 params.fit_params                   = extra.at("fit_params").get<bool>();
    if (extra.contains("image_min_tokens"))           params.image_min_tokens             = extra.at("image_min_tokens").get<int>();
    if (extra.contains("image_max_tokens"))           params.image_max_tokens             = extra.at("image_max_tokens").get<int>();
    if (extra.contains("mtmd_batch_max_tokens"))      params.mtmd_batch_max_tokens        = extra.at("mtmd_batch_max_tokens").get<int>();
    // false keeps the projector (image and audio encoders) on the CPU, like --no-mmproj-offload
    if (extra.contains("mmproj_use_gpu"))             params.mmproj_use_gpu               = extra.at("mmproj_use_gpu").get<bool>();
    if (extra.contains("media_path")) {
        // Gate for file:// URLs in chat image_url/input_audio parts. Matches
        // the behaviour of the amont --media-path flag: the path must be a
        // directory and end with a separator so it can be concatenated with
        // the relative path parsed from the file:// URL.
        std::string mp = extra.at("media_path").get<std::string>();
        if (!mp.empty() && mp.back() != '/') {
            mp.push_back('/');
        }
        params.media_path = std::move(mp);
    }

    // MTP drafting knobs. Only the speculative.draft fields are exposed
    // here; the on/off switch and draft model path live on the typed config.
    // Unknown keys are ignored on purpose, same convention as the rest of
    // apply_extra_json.
    if (extra.contains("mtp") && extra.at("mtp").is_object()) {
        const auto & mtp = extra.at("mtp");
        if (mtp.contains("n_max"))   params.speculative.draft.n_max   = mtp.at("n_max").get<int32_t>();
        if (mtp.contains("n_min"))   params.speculative.draft.n_min   = mtp.at("n_min").get<int32_t>();
        if (mtp.contains("p_min"))   params.speculative.draft.p_min   = mtp.at("p_min").get<float>();
        if (mtp.contains("p_split")) params.speculative.draft.p_split = mtp.at("p_split").get<float>();
    }

    // MoE expert placement and cache, like --cpu-moe / --n-cpu-moe /
    // --moe-cache-mib / --moe-cache-cpu-share. With the experts kept in host
    // memory (mmap'd), the MoE cache keeps the most used ones on the device
    // and reads the others from the model file when the model does not fit
    // in RAM (see docs/moe-cache.md).
    if (extra.contains("moe") && extra.at("moe").is_object()) {
        const auto & moe = extra.at("moe");
        if (moe.contains("cpu_moe") && moe.at("cpu_moe").get<bool>()) {
            params.tensor_buft_overrides.push_back(llm_ffn_exps_cpu_override());
        } else if (moe.contains("n_cpu_moe")) {
            const int32_t n = moe.at("n_cpu_moe").get<int32_t>();
            if (n < 0) {
                throw std::invalid_argument("extra_json: moe.n_cpu_moe must be >= 0");
            }
            llm_add_n_cpu_ffn_overrides(n, LLM_FFN_EXPS_REGEX, params.tensor_buft_overrides);
        }
        // Repacked CPU weights cannot be read from the mapped file by the cache.
        if (moe.value("stream", false)) {
            if (!moe.value("cpu_moe", false) || params.load_mode != LLAMA_LOAD_MODE_MMAP || params.n_gpu_layers == 0) {
                throw std::invalid_argument("moe.stream requires cpu_moe, mmap without mlock and GPU layers");
            }
            params.no_extra_bufts = true;
        }
        if (moe.contains("cache_fit")) {
            params.moe_cache_fit = moe.at("cache_fit").get<bool>() && params.n_gpu_layers != 0;
            auto & keep = params.moe_cache_fit_keep;
            keep.n_batch   = extra.contains("n_batch");
            keep.n_ubatch  = extra.contains("n_ubatch");
            keep.cpu_share = moe.contains("cache_cpu_share");
            keep.load_mode = true;
        }
        if (moe.contains("cache_mib")) {
            const int64_t mib = moe.at("cache_mib").get<int64_t>();
            if (mib < 0) {
                throw std::invalid_argument("extra_json: moe.cache_mib must be >= 0");
            }
            params.moe_cache_size = (size_t) mib*1024*1024;
        }
        if (moe.contains("cache_cpu_share")) {
            const float share = moe.at("cache_cpu_share").get<float>();
            if (share < 0.0f || share > 1.0f) {
                throw std::invalid_argument("extra_json: moe.cache_cpu_share must be in [0, 1]");
            }
            params.moe_cache_cpu_share = share;
        }
    }
}

// Like common_params_parse: the overrides end with an empty pattern, and the
// free entries are the buffer where the fit writes its own overrides.
static void pad_tensor_buft_overrides(common_params & params) {
    const size_t ntbo = llama_max_tensor_buft_overrides();
    if (params.tensor_buft_overrides.size() >= ntbo) {
        throw std::invalid_argument("extra_json: too many tensor buffer overrides");
    }
    params.tensor_buft_overrides.resize(ntbo, {nullptr, nullptr});
}

common_params params_translator::translate(const llama_engine_config & cfg) {
    if (cfg.model_path == nullptr || cfg.model_path[0] == '\0') {
        throw std::invalid_argument("model_path is required");
    }

    common_params p;

    p.model.path = cfg.model_path;

    if (cfg.context_size > 0) {
        p.n_ctx = cfg.context_size;
    }

    p.n_gpu_layers = cfg.gpu_layers;

    p.n_parallel = cfg.parallel_slots > 0 ? cfg.parallel_slots : 1;

    if (cfg.cpu_threads > 0) {
        p.cpuparams.n_threads       = cfg.cpu_threads;
        p.cpuparams_batch.n_threads = cfg.cpu_threads;
    } else {
        const int hw = static_cast<int>(std::thread::hardware_concurrency());
        if (hw > 0) {
            p.cpuparams.n_threads       = hw;
            p.cpuparams_batch.n_threads = hw;
        }
    }

    p.sampling.seed = cfg.seed;

    if (cfg.mtmd_projector_path != nullptr && cfg.mtmd_projector_path[0] != '\0') {
        p.mmproj.path = cfg.mtmd_projector_path;    
        // Disable context shifting when multimodal is enabled
        // This is because an media chunk may contain multiple tokens
        // and context shifting could break the media representation
        p.ctx_shift = false;
    }

    if (cfg.chat_template_override != nullptr && cfg.chat_template_override[0] != '\0') {
        p.chat_template = cfg.chat_template_override;
    }

    if (cfg.use_mmap && cfg.use_mlock) {
        p.load_mode = LLAMA_LOAD_MODE_MMAP_MLOCK;
    } else if (cfg.use_mmap) {
        p.load_mode = LLAMA_LOAD_MODE_MMAP;
    } else if (cfg.use_mlock) {
        p.load_mode = LLAMA_LOAD_MODE_MLOCK;
    } else {
        p.load_mode = LLAMA_LOAD_MODE_NONE;
    }
    p.flash_attn_type    = cfg.flash_attention ? LLAMA_FLASH_ATTN_TYPE_ENABLED
                                               : LLAMA_FLASH_ATTN_TYPE_AUTO;
    p.cache_type_k       = map_kv_cache_type(cfg.kv_cache_type);
    p.cache_type_v       = map_kv_cache_type(cfg.kv_cache_type);
    // Upstream now lets the MTP/draft context choose its KV cache type from
    // speculative.draft.*. Keep LlamaEngine's single KV knob applying to both
    // target and MTP contexts unless a dedicated draft KV option is added.
    p.speculative.draft.cache_type_k = p.cache_type_k;
    p.speculative.draft.cache_type_v = p.cache_type_v;
    p.sleep_idle_seconds = cfg.idle_pause_seconds;
    // Let llama_engine_set_log_level filter logs. Fitting must not replace the global logger.
    p.verbosity = LOG_LEVEL_DEBUG;

    // Multi-Token Prediction speculative decoding.
    // When enabled we make `types` contain *exactly* DRAFT_MTP; upstream
    // explicitly disables RS-based MTP in combination with other spec types
    // (see `server : disable RS-based MTP in combination with other spec
    // types`). If a draft model path is given, it overrides self-MTP.
    if (cfg.enable_mtp) {
        p.speculative.types = { COMMON_SPECULATIVE_TYPE_DRAFT_MTP };
        if (cfg.mtp_draft_model_path != nullptr && cfg.mtp_draft_model_path[0] != '\0') {
            p.speculative.draft.mparams.path = cfg.mtp_draft_model_path;
        }
    }

    // Server defaults that we want consistently applied for library use.
    p.embedding          = false;
    p.warmup             = false;
    p.use_jinja          = true;
    p.cache_prompt       = true;
    p.cont_batching      = true;
    p.kv_unified         = cfg.parallel_slots <= 1;
    p.default_template_kwargs["preserve_reasoning"] = "true";

    if (cfg.extra_json != nullptr && cfg.extra_json[0] != '\0') {
        json extra;
        try {
            extra = json::parse(cfg.extra_json);
        } catch (const common_json_error & e) {
            throw std::invalid_argument(std::string("extra_json: ") + e.what());
        }
        apply_extra_json(p, extra);
    }

    p.moe_cache_fit_keep.threads       = cfg.cpu_threads > 0;
    p.moe_cache_fit_keep.threads_batch = cfg.cpu_threads > 0;
    pad_tensor_buft_overrides(p);

    return p;
}

} // namespace llama_engine
