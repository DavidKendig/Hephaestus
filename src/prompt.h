// prompt.h - turns a conversation into the exact text layout Qwen4 was trained on.
//
// The result is one flat byte string in a canonical form: every run of text is
// preceded by HP_P_TEXT and every control token by HP_P_CTRL. Neither byte can
// occur in UTF-8, which gives two properties for free:
//   - text from a user can never turn into a control token such as <|im_end|>
//   - two prompts share a cached prefix exactly as far as their bytes are equal
#ifndef HP_PROMPT_H
#define HP_PROMPT_H

#include "base.h"

#define HP_P_CTRL '\xFF'
#define HP_P_TEXT '\xFE'

typedef struct hp_msg {
    const char *role;        // system, developer, user, assistant
    const char *content;
    const char *reasoning;   // assistant only, may be NULL
} hp_msg;

typedef struct hp_prompt {
    hp_buf p;                // canonical form
    size_t master_end;       // where the part that all conversations with this master context share ends
    size_t last_user;        // start of the last user message, 0 if there is none
    size_t answer;           // start of the header of the answer to generate
} hp_prompt;

bool hp_effort_valid(const char *effort);    // off, low, high, xhigh

// master may be NULL or empty. Everything must be valid UTF-8 (the JSON parser guarantees it).
bool hp_prompt_qwen4(hp_prompt *out, const char *effort, const char *master, const hp_msg *msgs, size_t n, hp_err *e);
void hp_prompt_free(hp_prompt *p);

void   hp_canon_text(hp_buf *b, const char *s, size_t n);     // appends to an open text run or starts one
void   hp_canon_ctrl(hp_buf *b, const char *token);
size_t hp_canon_common(const hp_buf *a, const hp_buf *b);     // length of the common prefix, never inside a UTF-8 sequence
// The run that contains position pos (or starts there). Returns false at the end.
// *ctrl tells its kind, [*from, *to) are its bytes from pos on, without the marker.
bool   hp_canon_next(const hp_buf *b, size_t *pos, bool *ctrl, size_t *from, size_t *to);
// The text as the model sees it, for tests and logs.
void   hp_canon_plain(const hp_buf *b, hp_buf *out);

#endif
