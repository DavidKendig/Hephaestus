// metrics.h - what the machine and the model process use, sampled once a second while somebody looks.
#ifndef HP_METRICS_H
#define HP_METRICS_H

#include "model.h"

typedef struct hp_metrics hp_metrics;

hp_metrics *hp_metrics_open(hp_model *m);
void        hp_metrics_close(hp_metrics *x);

typedef struct hp_hardware {
    char     cpu[128], gpu[128];     // gpu "" if there is no NVIDIA card
    int      cores, threads;
    uint64_t ram_total, vram_total;
} hp_hardware;
const hp_hardware *hp_metrics_hardware(const hp_metrics *x);

void hp_metrics_json(hp_metrics *x, int64_t after, hp_jw *out);     // array of samples, keeps the sampling alive

// Highest and average values between begin and end, for a benchmark.
typedef struct hp_peaks {
    uint64_t model_ram, model_private, vram;
    double   cpu, gpu;               // averages of the samples taken while the model was working, in percent
    int      n;
} hp_peaks;
void hp_metrics_watch(hp_metrics *x);
void hp_metrics_watched(hp_metrics *x, hp_peaks *out);

#endif
