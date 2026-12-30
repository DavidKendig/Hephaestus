// These tests use temporary models next to their executable. Refuse a pre-existing
// directory, a truncated path, or a link that would take cleanup outside it.
#ifndef HP_TEST_DIR_H
#define HP_TEST_DIR_H
#include "check.h"
#include "plat.h"
#include <stdlib.h>

static char test_root[1024];

static void make_test_dir(char *out, size_t cap, const char *name) {
    char bin[4096], base[4096], resolved[4096];
    unsigned r;
    hp_random(&r, sizeof r);
    hp_exe_dir(bin, sizeof bin);
    if (!*bin || !hp_abspath(bin, base, sizeof base) ||
        !hp_snprintf(test_root, sizeof test_root, "%s/%s-%08x", base, name, r) ||
        !hp_strcpy(out, cap, test_root) || hp_exists(out) || !hp_mkdirs(out) ||
        !hp_abspath(out, resolved, sizeof resolved) || strcmp(out, resolved)) {
        fprintf(stderr, "Could not create a private test directory.\n");
        exit(1);
    }
}

static bool remove_test_entry(const hp_dirent *e, void *parent) {
    char p[2000], resolved[2000];
    if (!hp_snprintf(p, sizeof p, "%s/%s", (const char *)parent, e->name) ||
        !hp_abspath(p, resolved, sizeof resolved) || strcmp(p, resolved) ||
        !hp_starts(p, test_root) || p[strlen(test_root)] != '/') {
        CHECK(false);
        return false;
    }
    if (e->is_dir) hp_list_dir(p, remove_test_entry, p);
    CHECK(hp_remove(p));
    return true;
}

static void remove_test_dir(void) {
    char resolved[2000];
    if (!*test_root || !hp_abspath(test_root, resolved, sizeof resolved) || strcmp(test_root, resolved)) {
        CHECK(false);
        return;
    }
    hp_list_dir(test_root, remove_test_entry, test_root);
    CHECK(hp_remove(test_root));
}
#endif
