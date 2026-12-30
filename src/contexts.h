// contexts.h - master contexts: Markdown files in one folder that the administrator maintains.
#ifndef HP_CONTEXTS_H
#define HP_CONTEXTS_H

#include "plat.h"

#define HP_CONTEXT_MAX (1 << 20)

// A plain file name that ends in ".md". Nothing that could name another folder or a device.
bool hp_context_id_ok(const char *id);

void hp_contexts_json(const char *dir, hp_jw *out);     // "contexts" in docs/api.md
// The text as the model gets it: valid UTF-8, no byte order mark, line feeds only. Codes: not_found, bad_context.
bool hp_context_read(const char *dir, const char *id, hp_buf *text, int64_t *mtime, hp_err *e);
// expected: the modification time the editor started from, or -1 to create a new file.
// Codes: bad_request, too_large, exists, changed_on_disk, not_found, io.
bool hp_context_save(const char *dir, const char *id, const char *text, size_t n, int64_t expected, int64_t *mtime, hp_err *e);

#endif
