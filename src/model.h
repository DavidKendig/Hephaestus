// model.h - the loaded model as the server sees it: one worker process, one queue of calls.
#ifndef HP_MODEL_H
#define HP_MODEL_H

#include "media.h"
#include "plat.h"

typedef struct hp_model hp_model;
typedef struct hp_call hp_call;

// Where the experts are that do not fit into the video memory:
// light: on the SSD, balanced: in file pages the system can take back, fast: in RAM that stays reserved.
enum { HP_LIGHT, HP_BALANCED, HP_FAST, HP_MEMORY_MODES };
extern const char *const hp_memory_names[HP_MEMORY_MODES];

// The part of the settings that takes effect when a model is loaded.
typedef struct hp_load_opts {
    int ctx, vram_reserve_mib;
    int draft_tokens;        // -1 = automatic
    int threads;             // 0 = automatic
    int memory;
} hp_load_opts;

typedef struct hp_model_cfg {
    const char *engine_dir, *media_engine_dir, *cache_dir, *log_path;
} hp_model_cfg;

hp_model *hp_model_open(const hp_model_cfg *cfg);
void      hp_model_shutdown(hp_model *m);       // ends the worker and all calls, and accepts no new ones
void      hp_model_close(hp_model *m);          // frees m, after every hp_call_end

// Both return at once, the work happens in the background. What kind of AI it is follows from the id, see media.h.
// file is what hp_hf_model_path gives for it.
void hp_model_load(hp_model *m, const char *id, const char *file, const hp_load_opts *o);
void hp_model_unload(hp_model *m);
// idle_ms: unload after this time without a call, 0 = never. The next call then loads it again, with these options.
void hp_model_settings(hp_model *m, const hp_load_opts *o, int64_t idle_ms);

void hp_model_state(hp_model *m, hp_jw *out);           // "worker" in docs/api.md
bool hp_model_uses(hp_model *m, const char *id);        // loaded or loading
bool hp_model_forget(hp_model *m, const char *id);      // stop automatic wake before deletion, false if in use
// Id and settings of the loaded model, with the numbers that the automatic ones became.
// false, and an empty id, when nothing is loaded. o may be NULL.
bool hp_model_loaded(hp_model *m, char *id, size_t cap, hp_load_opts *o);
bool hp_model_offered(hp_model *m, char *id, size_t cap);   // the model that a call would get now: loaded, loading or asleep

typedef struct hp_model_sample {
    int64_t     pid;         // 0 when there is no worker
    const char *phase;       // idle, load, prompt, generate, draw (an image or video AI at work, tokens stays 0)
    uint64_t    tokens;      // counts up while the phase stays the same
    uint64_t    phase_no;    // changes with every phase
} hp_model_sample;
void hp_model_sample_now(hp_model *m, hp_model_sample *out);

// A call is one request to the worker. Calls run one after the other, in the order in which they began.
// request is the line for the worker without the closing brace: {"op":"chat",...  The id is added here.
// kind: which kind of AI can answer it. Fails with "wrong_model" if another kind is loaded, which stays loaded then, and
// wakes a sleeping model only if it is of this kind.
// expected: non-NULL if this request was built for a specific model and must never reach another worker's model.
// exclusive: fail with "busy" instead of waiting.
hp_call *hp_call_begin(hp_model *m, hp_kind kind, const char *expected, const hp_buf *request, bool exclusive, hp_err *e);
// Waits up to ms for something new. Returns false when the call is over because the model is gone (*e says why).
//   *ev        the next event of the worker, to be freed by the caller, or NULL
//   *position  how many calls are ahead of this one, 0 when it runs
bool     hp_call_next(hp_call *c, uint32_t ms, hp_json **ev, int *position, hp_err *e);
int64_t  hp_call_queue_ms(const hp_call *c);
void     hp_call_end(hp_call *c);               // cancels it if it is not finished

#endif
