// engine_build.h - the releases of the two AI engines that this version of Hephaestus works with.
// The headers in third_party and the libraries in the engine folders must come from the same release, because llama.cpp
// takes parameter structs by value and both projects change their functions often. scripts/get-engine.* install exactly these.
#ifndef HP_ENGINE_BUILD_H
#define HP_ENGINE_BUILD_H
#define HP_ENGINE_BUILD "b13726"                     // llama.cpp, in engine/: chat and code
#define HP_MEDIA_ENGINE_BUILD "master-1352-400a530"  // stable-diffusion.cpp, in engine-media/: images and video
#ifdef _WIN32
#define HP_INSTALL_CHAT ".\\scripts\\get-engine.cmd"
#define HP_INSTALL_MEDIA HP_INSTALL_CHAT " -Media"
#else
#define HP_INSTALL_CHAT "./scripts/get-engine.sh"
#define HP_INSTALL_MEDIA HP_INSTALL_CHAT " media"
#endif
#endif
