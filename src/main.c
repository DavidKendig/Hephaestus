#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "worker.h"

static const char usage[] =
    "Hephaestus " HP_VERSION " - runs an AI model on this computer.\n\n"
    "  hephaestus [options]\n\n"
    "  --port N      port of the admin screen (default 7860)\n"
    "  --root DIR    folder that holds engine, contexts and data (default: found from the program's folder)\n"
    "  --data DIR    folder for models, settings and logs (default: data in the root folder)\n"
    "  --engine-root DIR  look for engine and engine-media here instead of under --root\n"
    "  --load        load the model that was used last\n"
    "  --no-open     do not open the admin screen in the browser\n"
    "  --version\n";

static hp_atomic stop;

static void on_interrupt(void) {
    hp_atomic_set(&stop, 1);
}

// The folder that holds "engine" or "contexts": the program's own, or up to three levels above it (build/bin in the source tree).
static void find_root(char *out, size_t cap) {
    char dir[1024], engine[1100], contexts[1100];
    hp_exe_dir(dir, sizeof dir);
    hp_strcpy(out, cap, dir);
    for (int i = 0; i < 4; i++) {
        hp_snprintf(engine, sizeof engine, "%s/engine", dir);
        hp_snprintf(contexts, sizeof contexts, "%s/contexts", dir);
        if (hp_is_dir(engine) || hp_is_dir(contexts)) {
            hp_strcpy(out, cap, dir);
            return;
        }
        char *cut = strrchr(dir, '/');
        if (!cut) return;
        *cut = 0;
    }
}

int main(int argc, char **argv) {
    hp_utf8_args(&argc, &argv);
    if (argc == 2 && !strcmp(argv[1], "--worker")) return hp_worker_main();
    hp_console_utf8();

    char root[1024];
    const char *data = NULL, *engine_root = NULL;
    int port = 7860;
    bool load = false, open = true;
    find_root(root, sizeof root);
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(arg, "--port") && value) {
            char *end;
            long v = strtol(value, &end, 10);
            if (*end || v < 1 || v > 65535) {
                fprintf(stderr, "--port must be a number from 1 to 65535.\n");
                return 2;
            }
            port = (int)v;
            i++;
        } else if (!strcmp(arg, "--root") && value) {
            if (!*value || !hp_strcpy(root, sizeof root, value)) {
                fputs("--root needs a nonempty folder path shorter than 1024 bytes.\n", stderr);
                return 2;
            }
            i++;
        } else if (!strcmp(arg, "--data") && value) {
            data = value;
            i++;
        } else if (!strcmp(arg, "--engine-root") && value) {
            engine_root = value;
            i++;
        } else if (!strcmp(arg, "--load")) load = true;
        else if (!strcmp(arg, "--no-open")) open = false;
        else if (!strcmp(arg, "--version")) {
            puts(HP_VERSION);
            return 0;
        } else {
            fputs(usage, !strcmp(arg, "--help") ? stdout : stderr);
            return !strcmp(arg, "--help") ? 0 : 2;
        }
    }

    hp_err e = {0};
    hp_app *app = hp_app_open(&(hp_app_cfg){root, data, engine_root}, &e);
    if (!app) {
        fprintf(stderr, "Hephaestus could not start: %s\n", e.msg);
        return 1;
    }
    hp_http *http = hp_http_start(&(hp_http_cfg){.port = port, .max_body = 16 << 20, .max_conns = 64, .handler = hp_app_handle, .ud = app}, &e);
    if (!http) {
        fprintf(stderr, "Hephaestus could not start: %s\n", e.msg);
        hp_app_close(app);
        return 1;
    }
    hp_on_interrupt(on_interrupt);
    char url[64];
    hp_snprintf(url, sizeof url, "http://127.0.0.1:%d/", port);
    printf("Hephaestus " HP_VERSION " is running. Admin screen: %s\nPress Ctrl+C to stop it.\n", url);
    fflush(stdout);
    if (load && !hp_app_load_last(app, &e)) hp_log(HP_LOG_WARN, "%s", e.msg);
    if (open) hp_open_browser(url);
    while (!hp_atomic_get(&stop)) hp_sleep_ms(250);

    puts("Stopping.");
    hp_app_shutdown(app);
    hp_http_stop(http);
    hp_app_close(app);
    return 0;
}
