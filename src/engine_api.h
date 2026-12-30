// engine_api.h - llama.cpp's C API, loaded at run time from the engine folder.
//
// Loading it dynamically keeps the server itself free of CUDA, lets one build of
// Hephaestus use the CUDA, Vulkan, Metal or CPU build of the engine, and gives a
// readable error when the engine is missing. Only the worker process loads it.
#ifndef HP_ENGINE_API_H
#define HP_ENGINE_API_H

#include "engine_build.h"
#include "plat.h"
#include "gguf.h"
#include "llama.h"

#define HP_LLAMA_FUNCTIONS(X) \
    X(llama_version) X(llama_backend_init) X(llama_log_set) \
    X(llama_model_default_params) X(llama_context_default_params) X(llama_sampler_chain_default_params) \
    X(llama_model_load_from_file) X(llama_model_free) X(llama_init_from_model) X(llama_free) \
    X(llama_model_get_vocab) X(llama_model_desc) X(llama_model_meta_val_str) X(llama_model_size) \
    X(llama_model_n_ctx_train) X(llama_model_n_embd_nextn) X(llama_model_n_layer_nextn) \
    X(llama_n_ctx) X(llama_n_batch) X(llama_n_rs_seq) X(llama_get_memory) \
    X(llama_memory_clear) X(llama_memory_seq_rm) X(llama_memory_seq_pos_max) \
    X(llama_state_seq_get_size_ext) X(llama_state_seq_get_data_ext) X(llama_state_seq_set_data_ext) \
    X(llama_state_seq_save_file) X(llama_state_seq_load_file) \
    X(llama_batch_ext_init) X(llama_batch_ext_free) X(llama_batch_ext_clear) X(llama_batch_ext_add_token) \
    X(llama_batch_ext_set_pos) X(llama_batch_ext_set_output_logits) X(llama_batch_ext_set_embd_state) \
    X(llama_batch_ext_set_embd_state_row) X(llama_process) X(llama_synchronize) \
    X(llama_get_logits_ith) X(llama_set_embeddings_nextn) X(llama_get_embeddings_nextn) \
    X(llama_get_embeddings_nextn_ith) X(llama_set_embeddings_nextn_dev) \
    X(llama_get_embeddings_nextn_rows) X(llama_set_embeddings_nextn_rows) X(llama_set_ctx_state_src) \
    X(llama_vocab_n_tokens) X(llama_vocab_is_eog) X(llama_vocab_is_control) X(llama_tokenize) X(llama_token_to_piece) \
    X(llama_sampler_chain_init) X(llama_sampler_chain_add) X(llama_sampler_apply) X(llama_sampler_accept) \
    X(llama_sampler_free) X(llama_sampler_init_greedy) X(llama_sampler_init_dist) X(llama_sampler_init_top_k) \
    X(llama_sampler_init_top_p) X(llama_sampler_init_min_p) X(llama_sampler_init_temp) X(llama_sampler_init_penalties)

#define HP_GGML_BASE_FUNCTIONS(X) \
    X(ggml_backend_dev_name) X(ggml_backend_dev_description) X(ggml_backend_dev_memory) X(ggml_backend_dev_type) \
    X(gguf_init_from_file) X(gguf_free) X(gguf_get_n_tensors) X(gguf_get_tensor_name) X(gguf_get_tensor_size)

#define HP_GGML_FUNCTIONS(X) \
    X(ggml_backend_load_all_from_path) X(ggml_backend_dev_count) X(ggml_backend_dev_get)

#define HP_GGML_CPU_BUFT(X) X(ggml_backend_cpu_buffer_type)

typedef struct hp_engine_api {
#define X(name) __typeof__(&name) name;
    HP_LLAMA_FUNCTIONS(X)
    HP_GGML_BASE_FUNCTIONS(X)
    HP_GGML_FUNCTIONS(X)
    HP_GGML_CPU_BUFT(X)
#undef X
    hp_err gpu_error; // set if the engine was installed for a graphics card and cannot use one: why
} hp_engine_api;

// Fills api from the libraries in dir. The libraries stay loaded until the process ends.
bool hp_engine_open(hp_engine_api *api, const char *dir, hp_err *e);

#endif
