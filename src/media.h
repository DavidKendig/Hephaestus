// media.h - the image and video AIs that this version offers.
//
// A chat model is one repository and one quantization. An image or video AI is a set of files from several repositories
// that only work together, with settings that its publisher trained it for. So these are fixed sets, each file pinned to
// a revision and a hash, and each set was tried with the engine before it was added.
#ifndef HP_MEDIA_H
#define HP_MEDIA_H

#include "base.h"

typedef enum { HP_CHAT, HP_IMAGE, HP_VIDEO, HP_KINDS } hp_kind;
extern const char *const hp_kind_names[HP_KINDS];    // "chat", "image", "video"

enum { HP_MEDIA_FILES = 6, HP_MEDIA_SIZES = 8, HP_MEDIA_SIGMAS = 12, HP_MEDIA_BLOCKS = 4 };

#define HP_MEDIA_LORA "lora"      // the role of a file that changes the diffusion model, for example to need fewer steps

typedef struct hp_media_file {
    const char *role;            // the option of stable-diffusion.cpp that takes its path, or HP_MEDIA_LORA
    const char *repo, *revision, *path;
    int64_t     size;
    const char *sha256;
} hp_media_file;

typedef struct hp_media {
    // "owner/repo:pack" like the id of a chat pack, and the folder below models. The parts of the names after the last
    // slash of the paths are the local file names, so they differ within a set.
    // Never rename or remove an entry: people have it on their disk.
    const char *id;
    hp_kind     kind;
    const char *name, *about;
    const char *license, *license_url;
    const char *terms;           // what a business must know before it uses this one, NULL if the licence allows everything usual
    hp_media_file files[HP_MEDIA_FILES];             // ends with role NULL, if not full
    int         steps;
    double      cfg;
    const char *sampler;
    float       sigmas[HP_MEDIA_SIGMAS];             // the noise levels it was trained for, ends with 0. Empty: chosen by the engine
    double      shift;           // moves these levels towards the start, 0: chosen by the engine
    const char *negative;        // what its publisher tells it to avoid. Has an effect only if cfg is above 1
    struct { int w, h; } sizes[HP_MEDIA_SIZES];      // the first is the default. Ends with 0, if not full
    int         fps, max_seconds;                    // video only
    int         vae_tile;        // decode the picture in tiles of this many pixels, 0: at once
    bool        edits;           // also takes a picture and changes it as the description says
    // The layers of the diffusion model and how many numbers go into each. They tell which LoRAs fit. Empty: it takes none
    struct { const char *name; int n; } blocks[HP_MEDIA_BLOCKS];
    int         width;
} hp_media;

// Replaced by the tests, by nothing else.
extern const hp_media *hp_media_list;
extern size_t hp_media_count;

const hp_media *hp_media_find(const char *id);       // upper and lower case are the same. NULL: not one of these
hp_kind         hp_media_kind(const char *id);       // everything else is a chat model
const char     *hp_media_file_name(const hp_media_file *f);   // the local file name
int64_t         hp_media_bytes(const hp_media *m);
int             hp_media_frames(const hp_media *m, int seconds);   // 0 for images


// ---- LoRAs: small files that people train to give an image AI a style, a subject or a skill ----
enum { HP_LORAS = 4 };           // how many one picture can use
#define HP_LORA_HEADER (16 << 20)                    // the longest description of its tensors that is read

// header: the JSON at the start of a .safetensors file. Returns one bit for each entry of hp_media_list that it fits.
// *lora: whether it is a LoRA at all.
uint32_t hp_lora_fits(const hp_json *header, bool *lora);

// The size of a PNG or JPEG picture, from its first bytes. false: it is something else
bool hp_image_size(const void *data, size_t n, int *w, int *h);
// The size of an edited picture: the shape of the original, about 1 megapixel at most, in steps of 16. false: too narrow
bool hp_edit_size(int w, int h, int *out_w, int *out_h);

#endif
