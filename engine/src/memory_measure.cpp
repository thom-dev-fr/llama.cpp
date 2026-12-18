#include "memory_measure.hpp"

#include "engine_core.hpp"
#include "params_translator.hpp"

#include "ggml.h"
#include "llama.h"
#include "mtmd.h"
#include "speculative.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>

namespace llama_engine {

using json = common_json;

static const char * row_kind_name(common_memory_breakdown_row::kind_t kind) {
    switch (kind) {
        case common_memory_breakdown_row::DEVICE:      return "device";
        case common_memory_breakdown_row::HOST:        return "host";
        case common_memory_breakdown_row::BUFFER_TYPE: return "buffer_type";
    }
    return "unknown";
}

static const char * flash_attn_name(llama_flash_attn_type type) {
    switch (type) {
        case LLAMA_FLASH_ATTN_TYPE_AUTO:     return "auto";
        case LLAMA_FLASH_ATTN_TYPE_DISABLED: return "disabled";
        case LLAMA_FLASH_ATTN_TYPE_ENABLED:  return "enabled";
    }
    return "unknown";
}

json memory_measure::report(const common_params & params,
                            const llama_model_params & mparams,
                            const llama_context_params & cparams,
                            const measured & m)
{
    // rows do not overlap: a buffer type is counted once, in its device, the host or its own row
    uint64_t model   = 0;
    uint64_t context = 0;
    uint64_t compute = 0;

    json rows = json::array();
    for (const auto & r : m.rows) {
        json row = {
            { "kind",          row_kind_name(r.kind)  },
            { "name",          r.name                 },
            { "model_bytes",   (uint64_t) r.model     },
            { "context_bytes", (uint64_t) r.context   },
            { "compute_bytes", (uint64_t) r.compute   },
        };
        if (!r.description.empty()) {
            row["description"] = r.description;
        }
        // device capacity is informative only, it is never added to the requirement
        if (r.kind == common_memory_breakdown_row::DEVICE && r.total > 0) {
            row["device_total_bytes"] = (uint64_t) r.total;
            row["device_free_bytes"]  = (uint64_t) std::max<int64_t>(r.free, 0);
        }
        rows.push_back(row);

        model   += r.model;
        context += r.context;
        compute += r.compute;
    }

    const bool has_projector = !params.mmproj.path.empty();
    const bool has_mtp       = std::find(params.speculative.types.begin(), params.speculative.types.end(),
                                         COMMON_SPECULATIVE_TYPE_DRAFT_MTP) != params.speculative.types.end();

    const bool projector_measured = !has_projector || m.projector.has_value();
    const bool mtp_draft_measured = !has_mtp       || m.mtp_draft.has_value();
    const uint64_t projector = m.projector.value_or(0);
    const uint64_t mtp_draft = m.mtp_draft.value_or(0);

    json warnings = json::array();
    if (!projector_measured) {
        warnings.push_back("the multimodal projector could not be measured: " + m.projector_error);
    } else if (has_projector) {
        warnings.push_back("projector bytes include the compute buffer of the warmup input, the largest the projector accepts");
    }
    if (!mtp_draft_measured) {
        warnings.push_back("the MTP draft context could not be measured: " + m.mtp_draft_error);
    }
    if (params.fit_params) {
        warnings.push_back("the load path fits unset parameters (context_size=0, gpu_layers=-1) to the free memory at load time, the loaded values can be lower than the measured ones");
    }
    warnings.push_back("compute bytes come from a no_alloc reservation and can be larger than the buffers of a loaded context");
    warnings.push_back("free device memory can change between this measurement and a load");

    return json {
        { "schema_version", schema_version },
        { "source",         "native"       },
        { "effective", {
            { "n_ctx",           m.n_ctx                               },
            { "n_ctx_train",     m.n_ctx_train                         },
            { "n_batch",         cparams.n_batch                       },
            { "n_ubatch",        cparams.n_ubatch                      },
            { "n_seq_max",       cparams.n_seq_max                     },
            { "kv_unified",      cparams.kv_unified                    },
            { "type_k",          ggml_type_name(cparams.type_k)        },
            { "type_v",          ggml_type_name(cparams.type_v)        },
            { "flash_attention", flash_attn_name(cparams.flash_attn_type) },
            { "gpu_layers",      mparams.n_gpu_layers                  },
            { "moe_cache_bytes", cparams.moe_cache_size                },
            { "moe_cache_allocated_bytes", m.moe.cache_bytes           },
            { "moe_mapped_expert_bytes",   m.moe.expert_bytes          },
            { "moe_cached_layers",         m.moe.layers                },
        }},
        { "rows", rows },
        { "required_bytes", {
            { "model",     model     },
            { "context",   context   },
            { "compute",   compute   },
            { "projector", projector },
            { "mtp_draft", mtp_draft },
            { "total",     model + context + compute + projector + mtp_draft },
        }},
        { "coverage", {
            { "model",     true               },
            { "context",   true               },
            { "projector", projector_measured },
            { "mtp_draft", mtp_draft_measured },
        }},
        { "complete", projector_measured && mtp_draft_measured },
        { "warnings", warnings },
    };
}

uint64_t memory_measure::draft_bytes(const std::vector<common_memory_breakdown_row> & rows, bool external,
                                     const common_fit_compute & main, const common_fit_compute & draft) {
    uint64_t bytes = 0;
    for (const auto & r : rows) {
        bytes += (external ? r.model : 0) + r.context + r.compute;
    }
    // A device can have multiple buffer types. Keep the full estimate if the layouts differ.
    if (!main.shareable || !draft.shareable || main.devices != draft.devices || main.buffers.size() != draft.buffers.size()) {
        return bytes;
    }
    uint64_t shared = 0;
    for (const auto & [buft, size] : draft.buffers) {
        auto it = main.buffers.find(buft);
        if (!buft || it == main.buffers.end()) {
            return bytes;
        }
        shared += std::min(it->second, size);
    }
    return bytes - shared;
}

// same draft context as the load path, see common_fit_apply(): an MTP context
// that follows the main context, on the weights of the main model unless an
// external draft model is set
static uint64_t measure_mtp_draft(const common_params & params, uint32_t n_ctx_main, const common_fit_compute & main) {
    const bool has_draft = params.speculative.has_dft();

    common_params params_dft = common_base_params_to_speculative(params);

    auto mparams_dft = common_model_params_to_llama(params_dft);
    auto cparams_dft = common_context_params_to_llama(params_dft);
    cparams_dft.ctx_type = LLAMA_CONTEXT_TYPE_MTP;
    cparams_dft.n_ctx    = n_ctx_main;
    cparams_dft.n_rs_seq = 0;

    common_fit_compute draft;
    const auto rows = common_fit_measure(params_dft.model.get_paths(), &mparams_dft, &cparams_dft,
                                         nullptr, nullptr, GGML_LOG_LEVEL_ERROR, &draft);
    return memory_measure::draft_bytes(rows, has_draft, main, draft);
}

// same projector params as the load path, see server_context, with the warmup
// that reserves the compute buffer of the largest input
static std::optional<uint64_t> measure_projector(common_params & params) {
    mtmd_context_params mparams = mtmd_context_params_default();
    mparams.use_gpu          = params.mmproj_use_gpu;
    mparams.device           = params.mmproj_device;
    mparams.print_timings    = false;
    mparams.n_threads        = params.cpuparams.n_threads;
    mparams.flash_attn_type  = params.flash_attn_type;
    // the load path skips the warmup, but the first image reserves the same compute buffer
    mparams.warmup           = true;
    mparams.image_min_tokens = params.image_min_tokens;
    mparams.image_max_tokens = params.image_max_tokens;
    mparams.batch_max_tokens = params.mtmd_batch_max_tokens;

    const mtmd_memory_usage usage = mtmd_get_memory_usage(params.mmproj.path.c_str(), mparams);
    if (usage.backend_mem_usage.empty()) {
        return std::nullopt;
    }
    uint64_t bytes = 0;
    for (const auto & [dev, size] : usage.backend_mem_usage) {
        bytes += size;
        if (params.moe_cache_fit && params.fit_params) {
            for (size_t i = 0; i < ggml_backend_dev_count() && i < params.fit_params_target.size(); ++i) {
                if (ggml_backend_dev_get(i) == dev) {
                    params.fit_params_target[i] += size;
                    break;
                }
            }
        }
    }
    return bytes;
}

llama_engine_status memory_measure::measure(const llama_engine_config & cfg,
                                            std::string &               out_json,
                                            std::string &               error)
{
    out_json.clear();
    error.clear();

    common_params params;
    try {
        params = params_translator::translate(cfg);
    } catch (const std::exception & e) {
        error = std::string("invalid config: ") + e.what();
        return LLAMA_ENGINE_ERR_INVALID_ARG;
    }

    engine_core::ensure_backend_initialized();

    llama_model_params mparams;
    llama_context_params cparams;

    measured m;
    {
        static std::mutex measure_mtx;
        std::lock_guard<std::mutex> lock(measure_mtx);
        common_fit_compute main;
        if (!params.mmproj.path.empty()) {
            m.projector = measure_projector(params);
            if (!m.projector) {
                m.projector_error = "mtmd could not create the projector";
            }
        }
        try {
            params.speculative.draft.ctx_paired = true;
            common_moe_cache_fit(params);
            mparams = common_model_params_to_llama(params);
            cparams = common_context_params_to_llama(params);
            m.rows = common_fit_measure(params.model.get_paths(), &mparams, &cparams,
                                        &m.n_ctx_train, &m.n_ctx, GGML_LOG_LEVEL_ERROR, cfg.enable_mtp ? &main : nullptr, &m.moe);
        } catch (const std::exception & e) {
            error = std::string("memory measurement failed: ") + e.what();
            return LLAMA_ENGINE_ERR_LOAD_FAILED;
        }

        // the main measurement is enough for a report: a part that fails is reported as not measured
        if (std::find(params.speculative.types.begin(), params.speculative.types.end(),
                      COMMON_SPECULATIVE_TYPE_DRAFT_MTP) != params.speculative.types.end()) {
            try {
                m.mtp_draft = measure_mtp_draft(params, m.n_ctx, main);
            } catch (const std::exception & e) {
                m.mtp_draft_error = e.what();
            }
        }
    }

    out_json = report(params, mparams, cparams, m).dump();
    return LLAMA_ENGINE_OK;
}

} // namespace llama_engine
