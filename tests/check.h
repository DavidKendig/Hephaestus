// check.h - the whole test framework. A test program returns the number of failed checks.
#ifndef HP_CHECK_H
#define HP_CHECK_H
#include <stdio.h>
#include <string.h>
static int hp_checks, hp_failed;
#define CHECK(cond) \
    do { \
        hp_checks++; \
        if (!(cond)) { \
            hp_failed++; \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)
#define CHECK_STR(got, want) \
    do { \
        const char *g_ = (got), *w_ = (want); \
        hp_checks++; \
        if (!g_ || strcmp(g_, w_) != 0) { \
            hp_failed++; \
            fprintf(stderr, "%s:%d: got \"%s\", want \"%s\"\n", __FILE__, __LINE__, g_ ? g_ : "(null)", w_); \
        } \
    } while (0)
#define CHECK_DONE() (printf("%d checks, %d failed\n", hp_checks, hp_failed), hp_failed != 0)
#endif
