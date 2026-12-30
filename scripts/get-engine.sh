#!/bin/sh
# Installs the AI engine (the official llama.cpp build b13726) into the engine folder, on Linux and macOS.
# With "media" as the first word: the engine for images and videos (the official stable-diffusion.cpp build
# master-1352-400a530) into the engine-media folder, on Linux.
#
#   scripts/get-engine.sh                 picks the build for this computer
#   scripts/get-engine.sh vulkan          cuda, vulkan or cpu (Linux). macOS always uses Metal
#   scripts/get-engine.sh media           the same for images and videos, also with cuda, vulkan or cpu behind it
#   ARCHIVES=/media/usb scripts/get-engine.sh    uses archives that were downloaded before
#
# Every archive is checked against the SHA-256 that GitHub publishes for the release.
set -eu
CDPATH=
die() { echo "$*" >&2; exit 1; }
script_dir=$(dirname "$0")
[ -n "$script_dir" ] || die "Could not find the installer directory."
here=$(cd "$script_dir/.." && pwd -P)
[ -n "${TARGET-default}" ] || die "TARGET cannot be empty."
if [ "${1:-}" = media ]; then
    shift
    kind=media engine=stable-diffusion.cpp
    build=master-1352-400a530   # must equal HP_MEDIA_ENGINE_BUILD in src/engine_build.h
    from=https://github.com/leejet/stable-diffusion.cpp/releases/download/$build
    main=libstable-diffusion target=${TARGET:-$here/engine-media}
    driver=525                  # CUDA 12
else
    kind=chat engine=llama.cpp
    build=b13726                # must equal HP_ENGINE_BUILD in src/engine_build.h
    from=https://github.com/ggml-org/llama.cpp/releases/download/$build
    main=libllama target=${TARGET:-$here/engine}
    driver=580                  # CUDA 13
fi
backend=${1:-auto}
[ -f "$here/third_party/$engine/LICENSE" ] || die "Could not find the engine license in the project directory."

system=$(uname -s)-$(uname -m)
if [ "$backend" = auto ]; then
    case $system in
        Darwin-*) backend=metal ;;
        # CUDA needs a card of the RTX 20 series or newer (compute capability 7.5) and a driver that is new enough
        *) if nvidia-smi --query-gpu=compute_cap,driver_version --format=csv,noheader 2>/dev/null |
                awk -F '[ ,]+' -v driver=$driver '$1 + 0 >= 7.5 && $2 + 0 >= driver { ok = 1 } END { exit !ok }'; then backend=cuda
           else
               if nvidia-smi -L >/dev/null 2>&1; then
                   echo "CUDA needs an RTX 20 series card or newer and driver $driver or newer. Using a fallback backend." >&2
               fi
               if ls /dev/dri/renderD* >/dev/null 2>&1; then backend=vulkan; else backend=cpu; fi
           fi ;;
    esac
fi
case $kind-$system-$backend in
    chat-Linux-x86_64-cuda) set -- \
        llama-$build-bin-ubuntu-cuda-13.5-x64.tar.gz b9029c4f2c72980cea2d5c2facc04fafc0b712a09b6dd3e7a2c8c705f190ed76 \
        cudart-llama-$build-bin-ubuntu-cuda-13.5-x64.tar.gz 97916e5d617561915856f3bf4aa9e70f46283f7834b76b9716175106b33c41d4 ;;
    chat-Linux-x86_64-vulkan) set -- llama-$build-bin-ubuntu-vulkan-x64.tar.gz 7bdfc2a62054618c4968483293cc51c375f75e8a9994720c1d52d0484bc935c3 ;;
    chat-Linux-x86_64-cpu) set -- llama-$build-bin-ubuntu-x64.tar.gz 3d9ca1807d3fa5f7d420995741bc728dc02cea6288ea0df34356f177b7e7ba2c ;;
    chat-Darwin-arm64-metal) set -- llama-$build-bin-macos-arm64.tar.gz 51f936d10509efdfce0ceb6f438037e240de186cd1c598c8df38e20519866bef ;;
    media-Linux-x86_64-cuda) set -- sd-master-400a530-bin-Linux-Ubuntu-24.04-x86_64-cuda12.zip 371de58a09cde25469771796e8d7fdd49d81d902bd8c722ec7bf110aa2abb4ef ;;
    media-Linux-x86_64-vulkan) set -- sd-master-400a530-bin-Linux-Ubuntu-24.04-x86_64-vulkan.zip 62a5d3f3913ec80cda499c2d2bd52e6d2e49eff6aa021dfbb2a5aa2bb8193d61 ;;
    media-Linux-x86_64-cpu) set -- sd-master-400a530-bin-Linux-Ubuntu-24.04-x86_64.zip d4ea6a1a1e3d98ae55efb136ea62c1e86406547896766fc14dd75cc75e9393dd ;;
    media-Darwin-*) echo "Images and videos are not supported on macOS yet. Chat works." >&2; exit 1 ;;
    *) echo "There is no $backend build of $engine for $system." >&2; exit 1 ;;
esac

# The archives of stable-diffusion.cpp are zip files with links inside, which not every program unpacks as links.
unpack() {
    case $1 in
        *.tar.gz) tar -xzf "$1" ;;
        *) if command -v cmake >/dev/null 2>&1; then cmake -E tar xf "$1"
           elif command -v unzip >/dev/null 2>&1; then unzip -q "$1"
           elif command -v bsdtar >/dev/null 2>&1; then bsdtar -xf "$1"
           else echo "Install unzip (for example: sudo apt install unzip), then run this again. Nothing was installed." >&2; return 1; fi ;;
    esac
}

# Never clear a caller-supplied directory, or assume its neighbours belong to this installation.
case "$target" in /*) ;; *) target=$PWD/$target ;; esac
while [ "${target%/}" != "$target" ]; do target=${target%/}; done
case "${target##*/}" in ''|.|..) die "Choose a dedicated engine directory." ;; esac
[ ! -L "$target" ] || die "The engine directory cannot be a symbolic link."
if [ -e "$target" ]; then
    [ -d "$target" ] || die "The target is not a directory: $target"
    entries=$(ls -A "$target")
    if [ -n "$entries" ]; then
        [ -f "$target/hephaestus-engine.json" ] && [ ! -L "$target/hephaestus-engine.json" ] ||
            die "The target contains other files. Choose a dedicated engine directory: $target"
    fi
fi
[ -n "${ARCHIVES:-}" ] || command -v curl >/dev/null 2>&1 || die "Install curl to download the engine, or set ARCHIVES to the folder with the archives."
command -v sha256sum >/dev/null 2>&1 || command -v shasum >/dev/null 2>&1 || die "Install sha256sum or shasum to check the engine."
if [ "$kind" = media ]; then
    command -v cmake >/dev/null 2>&1 || command -v unzip >/dev/null 2>&1 || command -v bsdtar >/dev/null 2>&1 ||
        die "Install unzip, cmake or bsdtar to unpack the image and video engine."
else
    command -v tar >/dev/null 2>&1 || die "Install tar to unpack the chat engine."
fi
echo "Installing $engine $build ($backend) into $target"
mkdir -p "$(dirname "$target")"
work=$(mktemp -d "$target.new.XXXXXXXX")
case "$work" in "$target".new.????????) ;; *) die "Could not create a private staging folder." ;; esac
readonly work
cleanup() {
    # Only this run's private staging folder, never the target or a previous installation.
    if [ -d "$work" ] && [ ! -L "$work" ]; then rm -rf -- "$work"; fi
}
trap cleanup EXIT
mkdir "$work/all"
while [ $# -gt 0 ]; do
    name=$1 sha=$2
    shift 2
    if [ -n "${ARCHIVES:-}" ]; then archive=$ARCHIVES/$name
    else
        archive=$work/$name
        curl --fail --location --retry 5 --progress-bar --output "$archive" "$from/$name"
    fi
    if command -v sha256sum >/dev/null 2>&1; then got=$(sha256sum "$archive"); else got=$(shasum -a 256 "$archive"); fi
    if [ "${got%% *}" != "$sha" ]; then echo "$name is damaged or not the expected file. Nothing was installed." >&2; exit 1; fi
    case "$archive" in /*) ;; *) archive=$PWD/$archive ;; esac
    (cd "$work/all" && unpack "$archive")
    [ -n "${ARCHIVES:-}" ] || rm "$archive"
done
# only the libraries, with the version links between them: the programs in the archive are not used
find "$work/all" \( -type f -o -type l \) \( -name "$main.*" -o -name 'libggml*' -o -name 'libcu*' -o -name 'libnv*' -o -name 'libomp*' -o -name 'libgomp*' \) \
    ! -name 'libggml-rpc*' -exec mv {} "$work/" \;
rm -rf -- "$work/all"
case "$system" in Darwin-*) ext=dylib ;; *) ext=so ;; esac
for lib in "$main" libggml-base libggml; do
    [ -f "$work/$lib.$ext" ] || die "The engine archive is missing $lib.$ext. Nothing was installed."
done
# A link that became a small text file, or points to nothing, would only show when the engine is loaded.
for f in "$work"/*.so* "$work"/*.dylib; do
    [ -L "$f" ] || [ -e "$f" ] || continue        # the pattern itself, when nothing matches it
    if [ ! -e "$f" ] || [ "$(wc -c < "$f")" -lt 1024 ]; then
        echo "The links in the archive were not unpacked correctly (${f##*/}). Install unzip, then run this again. Nothing was installed." >&2
        exit 1
    fi
done
cp "$here/third_party/$engine/LICENSE" "$work/LICENSE-$engine"
# read by hp_engine_open, which refuses any other build
printf '{"build": "%s", "backend": "%s"}\n' "$build" "$backend" > "$work/hephaestus-engine.json"
previous=$target.previous.${work##*.}
saved=no
if [ -e "$target" ]; then
    [ ! -e "$previous" ] && [ ! -L "$previous" ] || die "The backup path is already in use."
    mv "$target" "$previous"
    saved=yes
    echo "Previous folder saved in $previous"
fi
if ! mv "$work" "$target"; then
    if [ "$saved" = yes ] && [ ! -e "$target" ] && [ -d "$previous" ]; then mv "$previous" "$target"; fi
    die "Could not activate the new engine."
fi
trap - EXIT
echo "Done, $(du -sh "$target" | cut -f1)."
