#include <stdlib.h>

#include "check.h"
#include "contexts.h"

#define DIR "build/test_contexts"

static void put(const char *name, const char *data, size_t n) {
    char path[200];
    hp_snprintf(path, sizeof path, DIR "/%s", name);
    CHECK(hp_write_file(path, data, n, NULL));
}

static void test_names(void) {
    static const char *const good[] = {"general.md", "Sales team.md", "Büro.md", "a-b_c.d.md", "console.md", "com.md", "com10.md", "comp.md", "Lpta.md",
                                       "com\xC3\xA9rcio.md"};
    static const char *const bad[] = {"", ".md", "a.txt", "../a.md", "a/b.md", "a\\b.md", "C:a.md", "C:/a.md", "a.md/", "a.md:x.md", "a*.md", "a?.md", "a\"b.md",
                                      "<a>.md", "a|b.md", "a\nb.md", " a.md", ".hidden.md", "nul.md", "NUL.md", "con.x.md", "aux .md", "Com1.md", "lpt9.md",
                                      "COM\xC2\xB9.md", "conin$.md", "\xFF.md", "a.MD "};
    for (size_t i = 0; i < HP_COUNT(good); i++) if (!hp_context_id_ok(good[i])) CHECK_STR("refused", good[i]);
    for (size_t i = 0; i < HP_COUNT(bad); i++) if (hp_context_id_ok(bad[i])) CHECK_STR("accepted", bad[i]);
    char *longer = hp_alloc(200);
    memset(longer, 'a', 130);
    memcpy(longer + 130, ".md", 4);
    CHECK(!hp_context_id_ok(longer));
    free(longer);
    hp_checks += HP_COUNT(good) + HP_COUNT(bad);
}

static void test_read(void) {
    hp_buf b = {0};
    hp_err e = {0};
    int64_t t = 0;
    put("bom.md", "\xEF\xBB\xBF# T\xC3\xBCr\r\nline\rx\r\n", 19);
    CHECK(hp_context_read(DIR, "bom.md", &b, &t, &e) && t > 0);
    CHECK_STR(hp_buf_cstr(&b), "# T\xC3\xBCr\nline\rx\n");
    put("empty.md", "", 0);
    CHECK(hp_context_read(DIR, "empty.md", &b, &t, &e) && b.n == 0);
    put("latin1.md", "caf\xE9", 4);
    CHECK(!hp_context_read(DIR, "latin1.md", &b, &t, &e) && !strcmp(e.code, "bad_context"));
    put("nul.zero.md2", "x", 1);
    put("zero.md", "a\0b", 3);
    CHECK(!hp_context_read(DIR, "zero.md", &b, &t, &e) && !strcmp(e.code, "bad_context"));
    CHECK(!hp_context_read(DIR, "missing.md", &b, &t, &e) && !strcmp(e.code, "not_found"));
    CHECK(!hp_context_read(DIR, "../test_contexts/bom.md", &b, &t, &e) && !strcmp(e.code, "not_found"));
    char *big = hp_alloc(HP_CONTEXT_MAX + 1);
    memset(big, 'a', HP_CONTEXT_MAX + 1);
    put("big.md", big, HP_CONTEXT_MAX);
    CHECK(hp_context_read(DIR, "big.md", &b, &t, &e) && b.n == HP_CONTEXT_MAX);
    put("big.md", big, HP_CONTEXT_MAX + 1);
    CHECK(!hp_context_read(DIR, "big.md", &b, &t, &e) && !strcmp(e.code, "bad_context"));
    free(big);
    hp_buf_free(&b);
}

static void test_save(void) {
    hp_err e = {0};
    hp_buf b = {0};
    int64_t t = 0, t2 = 0;
    hp_remove(DIR "/new.md");
    CHECK(hp_context_save(DIR, "new.md", "one", 3, -1, &t, &e) && t > 0);
    CHECK(!hp_context_save(DIR, "new.md", "two", 3, -1, &t2, &e) && !strcmp(e.code, "exists"));
    CHECK(!hp_context_save(DIR, "new.md", "two", 3, t - 1, &t2, &e) && !strcmp(e.code, "changed_on_disk"));
    CHECK(hp_context_save(DIR, "new.md", "two", 3, t, &t2, &e) && t2 >= t);
    CHECK(hp_context_read(DIR, "new.md", &b, &t, &e) && !strcmp(b.p, "two") && t == t2);
    hp_remove(DIR "/new.md");
    CHECK(!hp_context_save(DIR, "new.md", "x", 1, t, &t2, &e) && !strcmp(e.code, "not_found"));
    CHECK(!hp_context_save(DIR, "../new.md", "x", 1, -1, &t2, &e) && !strcmp(e.code, "bad_request"));
    CHECK(!hp_context_save(DIR "/none", "new.md", "x", 1, -1, &t2, &e) && !strcmp(e.code, "not_found"));
    hp_buf_free(&b);
}

static void test_list(void) {
    put("t1.md", "\r\n\r\n##  Sales team ##\r\ntext", 27);
    put("t2.md", "no heading\n# late", 17);
    put("t3.md", "#", 1);
    hp_mkdirs(DIR "/folder.md");
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_contexts_json(DIR, &w);
    hp_json *j = hp_json_parse(b.p, b.n, NULL);
    int seen = 0;
    HP_JEACH(it, hp_jget(j, "items")) {
        const char *id = hp_jstr(it, "id", ""), *title = hp_jstr(it, "title", "");
        if (!strcmp(id, "t1.md")) { CHECK_STR(title, "Sales team"); seen++; }
        if (!strcmp(id, "t2.md")) { CHECK_STR(title, "t2"); seen++; }
        if (!strcmp(id, "t3.md")) { CHECK_STR(title, "t3"); seen++; }
        if (!strcmp(id, "bom.md")) { CHECK_STR(title, "T\xC3\xBCr"); seen++; }
        CHECK(strcmp(id, "folder.md") != 0 && hp_ends(id, ".md"));
    }
    CHECK(seen == 4);
    hp_json_free(j);
    hp_buf_clear(&b);
    w = hp_jw_to(&b);
    hp_contexts_json(DIR "/none", &w);
    j = hp_json_parse(b.p, b.n, NULL);
    CHECK(hp_jstr(j, "error", NULL) != NULL && hp_jget(j, "items")->len == 0);
    hp_json_free(j);
    hp_buf_free(&b);
}

int main(void) {
    CHECK(hp_mkdirs(DIR));
    test_names();
    test_read();
    test_save();
    test_list();
    return CHECK_DONE();
}
