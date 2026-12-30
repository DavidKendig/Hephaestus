#include "media.h"

#include <string.h>

const char *const hp_kind_names[HP_KINDS] = {"chat", "image", "video"};

#define APACHE "https://www.apache.org/licenses/LICENSE-2.0"

static const hp_media list[] = {
    {
        .id = "leejet/Z-Image-Turbo-GGUF:image-Q8_0", .kind = HP_IMAGE,
        .name = "Z-Image Turbo",
        .about = "Makes pictures from a description, also with readable text in them. 6 billion parameters, 8 steps.",
        .license = "Apache-2.0", .license_url = APACHE,
        .files = {
            {"diffusion_model_path", "leejet/Z-Image-Turbo-GGUF", "c61c0e422dc8b541b7548cf33a4ef8302b0f8085", "z_image_turbo-Q8_0.gguf",
             INT64_C(6577440704), "df1c5baa86d1398c979495a6072dbcee79444fdb884a2445582ba0769c44e9a1"},
            {"llm_path", "Qwen/Qwen3-4B-GGUF", "bc640142c66e1fdd12af0bd68f40445458f3869b", "Qwen3-4B-Q8_0.gguf",
             INT64_C(4280404704), "8c2f07f26af9747e41988551106f149b03eb9b5cb6df636027b6bf6278473300"},
            {"vae_path", "Comfy-Org/Z-Image-Turbo", "6fc90a3b1b653e935a0d175e260736de25b84df5", "split_files/vae/ae.safetensors",
             INT64_C(335304388), "afc8e28272cd15db3919bacdb6918ce9c1ed22e96cb12c4d5ed0fba823529e38"},
        },
        .steps = 8, .cfg = 1, .sampler = "euler",
        .sizes = {{1024, 1024}, {1280, 720}, {720, 1280}, {1216, 832}, {832, 1216}, {512, 512}},
    },
    {
        .id = "Green-Sky/FastWan2.2-TI2V-5B-FullAttn-GGUF:video-Q8_0", .kind = HP_VIDEO,
        .name = "FastWan 2.2",
        .about = "Makes short videos without sound from a description. 5 billion parameters, 3 steps.",
        .license = "Apache-2.0", .license_url = APACHE,
        .files = {
            {"diffusion_model_path", "Green-Sky/FastWan2.2-TI2V-5B-FullAttn-GGUF", "3e8fe5537b1200654868aa24ea8d0f4012fb3a1e",
             "FastWan2.2-TI2V-5B-q8_0.gguf", INT64_C(5412844128), "b62f50ff87c4dfa2910c6883d45015e05b709366581698b302e259e7f25c9208"},
            {"t5xxl_path", "city96/umt5-xxl-encoder-gguf", "b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7", "umt5-xxl-encoder-Q8_0.gguf",
             INT64_C(6043068256), "2521d4de0bf9e1cc6549866463ceae85e4ec3239bc6063f7488810be39033bbc"},
            {"vae_path", "Comfy-Org/Wan-2.2", "5df3a4a3ed0628002308022198249dbbbd045d09", "split_files/vae/wan2.2_vae.safetensors",
             INT64_C(1409400960), "e40321bd36b9709991dae2530eb4ac303dd168276980d3e9bc4b6e2b75fed156"},
        },
        .steps = 3, .cfg = 1, .sampler = "lcm", .sigmas = {1.0f, 0.757f, 0.522f, 0},
        .sizes = {{832, 480}, {480, 832}},
        .fps = 16, .max_seconds = 5, .vae_tile = 256,
    },
    {
        .id = "leejet/FLUX.2-klein-4B-GGUF:image-Q8_0", .kind = HP_IMAGE,
        .name = "FLUX.2 klein",
        .about = "Makes pictures from a description, faster than Z-Image Turbo. 4 billion parameters, 4 steps.",
        .license = "Apache-2.0", .license_url = APACHE,
        .files = {
            {"diffusion_model_path", "leejet/FLUX.2-klein-4B-GGUF", "3b1f5a9dc3abb32238b053aeb3d823c30afdacbd", "flux-2-klein-4b-Q8_0.gguf",
             INT64_C(4300629440), "0bba6951258ec8f92d51114a8fa13e66828297bfff58a738f52729b3ef66fa28"},
            {"llm_path", "Qwen/Qwen3-4B-GGUF", "bc640142c66e1fdd12af0bd68f40445458f3869b", "Qwen3-4B-Q8_0.gguf",
             INT64_C(4280404704), "8c2f07f26af9747e41988551106f149b03eb9b5cb6df636027b6bf6278473300"},
            {"vae_path", "Comfy-Org/Flux-2-Klein-4B", "5b3abca5c0dc1ecd4eaf3340868d09063fc1c965", "split_files/vae/flux2-vae.safetensors",
             INT64_C(336211292), "868fe7b343cc8f3a19dbcfcafbc3d5f888802be3f89bd81b65b3621a066ce8f3"},
        },
        .steps = 4, .cfg = 1, .sampler = "euler",
        .sizes = {{1024, 1024}, {1280, 720}, {720, 1280}, {1216, 832}, {832, 1216}, {512, 512}},
    },
    {
        .id = "unsloth/Qwen-Image-2512-GGUF:image-Q4_K_M", .kind = HP_IMAGE,
        .name = "Qwen Image",
        .about = "Makes pictures from a description, the best of the three at longer texts in them, and by far the slowest. 20 billion parameters, 8 steps.",
        .license = "Apache-2.0", .license_url = APACHE,
        .files = {
            {"diffusion_model_path", "unsloth/Qwen-Image-2512-GGUF", "899597deea5b6e8593a021684b4571e06b59ebea", "qwen-image-2512-Q4_K_M.gguf",
             INT64_C(13299575328), "134aa66a4cb27b46e7528486a37d87736a03e48cea6ba88e5de2068543ec6bcc"},
            {"llm_path", "unsloth/Qwen2.5-VL-7B-Instruct-GGUF", "68bb8bc4b7df5289c143aaec0ab477a7d4051aab", "Qwen2.5-VL-7B-Instruct-Q6_K.gguf",
             INT64_C(6254197632), "15f3ccbef1e7020939d8c32501d66a777df46b1b3ace9ddec37b5d2df102a89f"},
            {"vae_path", "Comfy-Org/Qwen-Image_ComfyUI", "1f12b17be14c89b026c51a91d67c32f84bb047bc", "split_files/vae/qwen_image_vae.safetensors",
             INT64_C(253806246), "a70580f0213e67967ee9c95f05bb400e8fb08307e017a924bf3441223e023d1f"},
            {HP_MEDIA_LORA, "lightx2v/Qwen-Image-2512-Lightning", "4609161e308ce82018a42c2a0c9b107e865bb751",
             "Qwen-Image-2512-Lightning-8steps-V1.0-bf16.safetensors",
             INT64_C(849608296), "b48fb1a8edd939354579c1cf0b403c92f28879b32dddbaaa91b9d424bfc72081"},
        },
        // 1, 7/8 ... 1/8 with a shift of 3, as in the publisher's generate_with_diffusers.py
        .steps = 8, .cfg = 1, .sampler = "euler", .sigmas = {1.0f, 0.954545f, 0.9f, 0.833333f, 0.75f, 0.642857f, 0.5f, 0.3f, 0},
        .sizes = {{1024, 1024}, {1328, 1328}, {1280, 720}, {720, 1280}, {1664, 928}, {928, 1664}, {512, 512}},
    },
    {
        .id = "QuantStack/Wan2.2-TI2V-5B-GGUF:video-Q8_0", .kind = HP_VIDEO,
        .name = "Wan 2.2",
        .about = "The model that FastWan was made from. It draws in 30 steps instead of 3, so it takes much longer. 5 billion parameters.",
        .license = "Apache-2.0", .license_url = APACHE,
        .files = {
            {"diffusion_model_path", "QuantStack/Wan2.2-TI2V-5B-GGUF", "57437632ddd08bdcbd1508c866aa22e126ed51d2",
             "Wan2.2-TI2V-5B-Q8_0.gguf", INT64_C(5400179040), "57bece983817ab2f957546683bb670f13be7d99022d45674840cd999a050ea8f"},
            {"t5xxl_path", "city96/umt5-xxl-encoder-gguf", "b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7", "umt5-xxl-encoder-Q8_0.gguf",
             INT64_C(6043068256), "2521d4de0bf9e1cc6549866463ceae85e4ec3239bc6063f7488810be39033bbc"},
            {"vae_path", "Comfy-Org/Wan-2.2", "5df3a4a3ed0628002308022198249dbbbd045d09", "split_files/vae/wan2.2_vae.safetensors",
             INT64_C(1409400960), "e40321bd36b9709991dae2530eb4ac303dd168276980d3e9bc4b6e2b75fed156"},
        },
        .steps = 30, .cfg = 5, .sampler = "euler", .shift = 5,
        .negative = "色调艳丽，过曝，静态，细节模糊不清，字幕，风格，作品，画作，画面，静止，整体发灰，最差质量，低质量，JPEG压缩残留，丑陋的，残缺的，"
                    "多余的手指，画得不好的手部，画得不好的脸部，畸形的，毁容的，形态畸形的肢体，手指融合，静止不动的画面，杂乱的背景，三条腿，背景人很多，倒着走",
        .sizes = {{832, 480}, {480, 832}},
        .fps = 16, .max_seconds = 5, .vae_tile = 256,
    },
};

const hp_media *hp_media_list = list;
size_t hp_media_count = HP_COUNT(list);

const hp_media *hp_media_find(const char *id) {
    for (size_t i = 0; i < hp_media_count; i++) if (hp_ieq(hp_media_list[i].id, id)) return &hp_media_list[i];
    return NULL;
}

hp_kind hp_media_kind(const char *id) {
    const hp_media *m = hp_media_find(id);
    return m ? m->kind : HP_CHAT;
}

const char *hp_media_file_name(const hp_media_file *f) {
    const char *slash = strrchr(f->path, '/');
    return slash ? slash + 1 : f->path;
}

int64_t hp_media_bytes(const hp_media *m) {
    int64_t sum = 0;
    for (int i = 0; i < HP_MEDIA_FILES && m->files[i].role; i++) sum += m->files[i].size;
    return sum;
}

// These models work on groups of 4 or 8 frames after the first one.
int hp_media_frames(const hp_media *m, int seconds) {
    return m->kind == HP_VIDEO ? seconds * m->fps + 1 : 0;
}
