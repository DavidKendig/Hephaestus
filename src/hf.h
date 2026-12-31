// hf.h - model packs from Hugging Face: list, download, verify, install.
#ifndef HP_HF_H
#define HP_HF_H

#include "media.h"
#include "plat.h"

typedef struct hp_hf hp_hf;

// models_dir/<owner>/<repo>/<pack>/...gguf (or .safetensors, for the AIs of media.h) plus hephaestus.json, which is written last:
// a pack is installed exactly when that file exists and every file it lists has the right size.
// Unfinished downloads found there appear as "paused" and can be resumed.
hp_hf *hp_hf_open(const char *models_dir, hp_err *e);
void   hp_hf_stop(hp_hf *h);                     // ends all waiting for the network, also in calls that are running
void   hp_hf_close(hp_hf *h);                    // pauses running downloads, keeps their progress

// Asks Hugging Face which packs (quantizations) and LoRAs a repository has. Blocks for a network request.
// Writes one object, see docs/api.md "GET /api/hf/repo".
bool hp_hf_repo(hp_hf *h, const char *repo, hp_jw *out, hp_err *e);

// Starts or resumes a download. id is "<owner>/<repo>:<pack>". A LoRA that fits none of the AIs of media.h fails before its download.
bool hp_hf_start(hp_hf *h, const char *id, hp_err *e);
bool hp_hf_pause(hp_hf *h, const char *id, hp_err *e);
bool hp_hf_cancel(hp_hf *h, const char *id, hp_err *e);   // also deletes the partial files
bool hp_hf_delete(hp_hf *h, const char *id, hp_err *e);   // an installed pack

void hp_hf_downloads(hp_hf *h, hp_jw *out);      // array, see docs/api.md
void hp_hf_models(hp_hf *h, hp_jw *out);         // array, see docs/api.md
// The image and video AIs of media.h, with what is still to download. Array, see docs/api.md
void hp_hf_media(hp_hf *h, hp_jw *out);
void hp_hf_loras(hp_hf *h, hp_jw *out);          // the installed LoRAs, which hp_hf_models leaves out. Array, see docs/api.md
// The file of an installed LoRA. Fails if it does not fit this AI.
bool hp_hf_lora_path(hp_hf *h, const char *id, const hp_media *ai, char *file, size_t cap, hp_err *e);
// The id of an installed pack as it is spelled in the list, whatever the case of want. want "": of the first pack of this kind.
bool hp_hf_find(hp_hf *h, const char *want, hp_kind kind, char *id, size_t cap);
// The first file of a chat pack, the folder of an image or video AI.
bool hp_hf_model_path(hp_hf *h, const char *id, char *file, size_t cap, hp_err *e);

#endif
