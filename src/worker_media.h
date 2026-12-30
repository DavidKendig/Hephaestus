// worker_media.h - the part of the worker process that makes images and videos with stable-diffusion.cpp.
//
// llama.cpp and stable-diffusion.cpp each bring their own version of the ggml libraries under the same names, so one
// process can only use one of the two. Which one is decided by the first "load".
#ifndef HP_WORKER_MEDIA_H
#define HP_WORKER_MEDIA_H

#include "plat.h"

// Implemented by worker_media.c. All but the last are called by the main thread of the worker.
bool hp_media_load(const hp_json *req, hp_err *e);   // sends "ready" itself. After a failure the process ends
void hp_media_make(const hp_json *req);              // answers with "done" or "error" in any case
void hp_media_cancel(void);                          // called by the reader thread after hp_cancelled() became true for the running job

// Implemented by worker.c.
hp_jw hp_ev_begin(const char *ev, int64_t id);       // main thread only, one event at a time. id 0: without
void  hp_ev_send(hp_jw *w);
void  hp_ev_error(const char *ev, int64_t id, const hp_err *e);
bool  hp_cancelled(int64_t id);                      // the server asked for it, or is gone

#endif
