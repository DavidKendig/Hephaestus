#include "prompt.h"

#include <string.h>

bool hp_effort_valid(const char *s) {
    return s && (!strcmp(s, "off") || !strcmp(s, "low") || !strcmp(s, "high") || !strcmp(s, "xhigh"));
}

// The kind of the run that is open at the end of b, 0 if b is empty.
static char open_run(const hp_buf *b, size_t end) {
    for (size_t i = end; i-- > 0;) {
        if (b->p[i] == HP_P_CTRL || b->p[i] == HP_P_TEXT) return b->p[i];
    }
    return 0;
}

void hp_canon_text(hp_buf *b, const char *s, size_t n) {
    if (!n) return;
    if (open_run(b, b->n) != HP_P_TEXT) hp_buf_ch(b, HP_P_TEXT);
    // the callers pass valid UTF-8, except for bytes that a model generated: keep the markers unambiguous
    for (size_t i = 0, run = 0; i <= n; i++) {
        if (i == n || s[i] == HP_P_CTRL || s[i] == HP_P_TEXT) {
            hp_buf_add(b, s + run, i - run);
            if (i < n) hp_buf_str(b, "\xEF\xBF\xBD");
            run = i + 1;
        }
    }
}

void hp_canon_ctrl(hp_buf *b, const char *token) {
    hp_buf_ch(b, HP_P_CTRL);
    hp_buf_str(b, token);
}

size_t hp_canon_common(const hp_buf *a, const hp_buf *b) {
    size_t n = a->n < b->n ? a->n : b->n, i = 0;
    while (i < n && a->p[i] == b->p[i]) i++;
    // Also when one of them ends there: a generated text can end with half a character.
    while (i > 0 && ((i < a->n && ((unsigned char)a->p[i] & 0xC0) == 0x80) || (i < b->n && ((unsigned char)b->p[i] & 0xC0) == 0x80))) i--;
    return i;
}

bool hp_canon_next(const hp_buf *b, size_t *pos, bool *ctrl, size_t *from, size_t *to) {
    size_t i = *pos;
    if (i >= b->n) return false;
    char kind;
    if (b->p[i] == HP_P_CTRL || b->p[i] == HP_P_TEXT) kind = b->p[i++];
    else kind = open_run(b, i);
    size_t end = i;
    while (end < b->n && b->p[end] != HP_P_CTRL && b->p[end] != HP_P_TEXT) end++;
    *ctrl = kind == HP_P_CTRL;
    *from = i;
    *to = end;
    *pos = end;
    return true;
}

void hp_canon_plain(const hp_buf *b, hp_buf *out) {
    size_t pos = 0, from, to;
    bool ctrl;
    while (hp_canon_next(b, &pos, &ctrl, &from, &to)) hp_buf_add(out, b->p + from, to - from);
}

static void text(hp_buf *b, const char *s) {
    hp_canon_text(b, s, strlen(s));
}

static void turn(hp_buf *b, const char *role, const char *content) {
    hp_canon_ctrl(b, "<|im_start|>");
    text(b, role);
    text(b, "\n");
    text(b, content);
    hp_canon_ctrl(b, "<|im_end|>");
    text(b, "\n");
}

// Follows the chat template that Qwen publishes for Qwen4 (text only, no tools), with preserve_thinking on:
// earlier thinking stays in the prompt, so a conversation only ever grows and its cached state stays valid.
// One difference: the template trims assistant text. It is kept as generated here, for the same reason.
bool hp_prompt_qwen4(hp_prompt *out, const char *effort, const char *master, const hp_msg *msgs, size_t n, hp_err *e) {
    memset(out, 0, sizeof *out);
    hp_buf *b = &out->p;
    if (!hp_effort_valid(effort)) return hp_fail(e, "bad_request", "The thinking level must be off, low, high or xhigh.");
    hp_canon_ctrl(b, "<|im_start|>");
    text(b, "system\nReasoning effort is set to ");
    text(b, effort);
    text(b, ".");
    hp_canon_ctrl(b, "<|im_end|>");
    text(b, "\n");
    if (master && *master) turn(b, "system", master);
    out->master_end = b->n;
    for (size_t i = 0; i < n; i++) {
        const hp_msg *m = &msgs[i];
        if (!strcmp(m->role, "user")) {
            out->last_user = b->n;
            turn(b, "user", m->content);
        } else if (!strcmp(m->role, "system") || !strcmp(m->role, "developer")) {
            turn(b, "system", m->content);
        } else if (!strcmp(m->role, "assistant")) {
            hp_canon_ctrl(b, "<|im_start|>");
            text(b, "assistant\n");
            hp_canon_ctrl(b, "<think>");
            if (m->reasoning) text(b, m->reasoning);
            hp_canon_ctrl(b, "</think>");
            text(b, m->content);
            hp_canon_ctrl(b, "<|im_end|>");
            text(b, "\n");
        } else {
            hp_fail(e, "bad_request", "Unknown message role \"%.40s\". Use system, user or assistant.", m->role);
            hp_prompt_free(out);
            return false;
        }
    }
    out->answer = b->n;
    hp_canon_ctrl(b, "<|im_start|>");
    text(b, "assistant\n");
    hp_canon_ctrl(b, "<think>");
    if (!strcmp(effort, "off")) hp_canon_ctrl(b, "</think>");
    return true;
}

void hp_prompt_free(hp_prompt *p) {
    hp_buf_free(&p->p);
}
