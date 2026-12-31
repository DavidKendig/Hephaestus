// app.h - the server application: configuration, API and admin screen.
#ifndef HP_APP_H
#define HP_APP_H

#include "hf.h"
#include "http.h"
#include "metrics.h"
#include "model.h"

typedef struct hp_mode {
    const char *id, *name;
    hp_kind kind;                // the kind of AI it uses. The members after note are for chat models only
    const char *note;            // why it is not available, NULL if it is
    char   context_id[128];      // "" for none
    char   effort[8];
    double temperature;          // below 0: the publisher's value
    int    max_tokens;
} hp_mode;

enum { HP_N_MODES = 5 };

typedef struct hp_app {
    char root[1024], data_dir[1024], engine_dir[1024], media_engine_dir[1024], models_dir[1024], config_path[1100], bench_path[1100];
    hp_mutex lock;               // guards everything down to bench_*
    hp_mode modes[HP_N_MODES];
    int mode;
    hp_load_opts opts;
    int idle_unload_min;
    char contexts_dir[1024];
    char last_model[HP_KINDS][300];
    bool bench_running, bench_cancel;
    double bench_progress;
    hp_err bench_error;
    hp_buf bench_results;        // JSON objects separated by commas, newest first

    hp_hf *hf;
    hp_model *model;
    hp_metrics *metrics;
    hp_thread *bench_thread;
    struct hp_desk *desk;        // other AIs that use this server
} hp_app;

typedef struct hp_app_cfg {
    const char *root;            // holds engine/, contexts/ and data/
    const char *data_dir;        // NULL: root/data
    const char *engine_root;     // NULL: use root for engine/ and engine-media/
} hp_app_cfg;

hp_app *hp_app_open(const hp_app_cfg *cfg, hp_err *e);
void    hp_app_shutdown(hp_app *a);                    // answers under way end, so that the HTTP server can stop
void    hp_app_close(hp_app *a);
bool    hp_app_load_last(hp_app *a, hp_err *e);
bool    hp_app_load(hp_app *a, const char *id, hp_err *e);         // returns at once, see hp_model_load
void    hp_app_handle(hp_req *r, const hp_req_info *info, void *app);

// chat.c
void hp_chat_completions(hp_app *a, hp_req *r, const hp_req_info *info);
int  hp_status_of(const hp_err *e);                    // HTTP status for an error code
void hp_reply_err(hp_req *r, const hp_err *e);
void hp_sse_fail(hp_req *r, const hp_err *e);          // the same as the last event of a stream that has begun
bool hp_no_tools(const hp_json *body, hp_err *e);      // false for a request that brings tools

// generate.c
void hp_generations(hp_app *a, hp_req *r, const hp_req_info *info, hp_kind kind);   // POST /v1/images/generations and /v1/videos/generations
// The same for a caller inside this program. alive is asked about once a second. False without *e if it says no.
bool hp_make(hp_app *a, hp_kind kind, const hp_json *body, bool (*alive)(void *ud), void *ud, hp_buf *out, hp_err *e);

// mcp_server.c: other AIs use this server through MCP, and a person allows what changes something
typedef struct hp_desk hp_desk;
hp_desk *hp_desk_open(void);
void     hp_desk_shutdown(hp_desk *d);                 // refuses everything that still waits
void     hp_desk_close(hp_desk *d);
void     hp_desk_json(hp_desk *d, hp_jw *out);         // [{"id","who","title","detail","asked_ms"}], what waits for a person
bool     hp_desk_answer(hp_desk *d, int64_t id, bool allow, hp_err *e);
void     hp_mcp_serve(hp_app *a, hp_req *r, const hp_req_info *info);     // POST /mcp

// bench.c
bool hp_bench_start(hp_app *a, const hp_json *body, hp_err *e);
void hp_bench_cancel(hp_app *a);
void hp_bench_json(hp_app *a, hp_jw *w);               // a->lock is held
void hp_bench_open(hp_app *a);                         // reads earlier results

// ui_files.c, generated from ui/ by the build
typedef struct hp_ui_file {
    const char *path, *type;
    const unsigned char *data;
    size_t n;
} hp_ui_file;
extern const hp_ui_file hp_ui_files[];                 // ends with path NULL

#endif
