#!/bin/sh
# Package the release server and the two checked CPU engines. No model files.
set -eu
cd "$(dirname "$0")/.."
[ "$(uname -sm)" = "Linux x86_64" ] || { echo "Requires x86-64 Linux." >&2; exit 1; }
tool=${APPIMAGETOOL:-appimagetool}
command -v "$tool" >/dev/null || { echo "Set APPIMAGETOOL to the path of appimagetool." >&2; exit 1; }
./scripts/build.sh -DHP_ASAN=OFF -DCMAKE_SKIP_RPATH=ON
version=$(build/bin/hephaestus --version)
out=Hephaestus-$version-x86_64.AppImage
work=$(mktemp -d "$PWD/build/package.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
app=$work/Hephaestus.AppDir
share=$app/usr/share/hephaestus
lib=$app/usr/lib/hephaestus
mkdir -p "$share/contexts" "$lib" "$app/usr/bin"
install -m 755 build/bin/hephaestus "$app/usr/bin/"
install -m 755 scripts/appimage/AppRun "$app/"
id=io.github.DavidKendig.Hephaestus
mkdir -p "$app/usr/share/applications"
cp scripts/appimage/hephaestus.desktop "$app/usr/share/applications/$id.desktop"
ln -s "usr/share/applications/$id.desktop" "$app/$id.desktop"
magick -background none ui/icon.svg -resize 256x256 -strip "$app/hephaestus.png"
mkdir -p "$app/usr/share/metainfo"
cp scripts/appimage/hephaestus.appdata.xml "$app/usr/share/metainfo/$id.appdata.xml"
cp LICENSE "$share/"
cp contexts/general.md contexts/coding.md "$share/contexts/"
TARGET="$lib/engine" ./scripts/get-engine.sh cpu
TARGET="$lib/engine-media" ./scripts/get-engine.sh media cpu

# The engine installer creates private directories. The image must work for other users.
chmod -R a+rX "$app"
set --
if [ -n "${APPIMAGE_RUNTIME:-}" ]; then set -- --runtime-file "$APPIMAGE_RUNTIME"; fi
ARCH=x86_64 "$tool" "$@" "$app" "$work/$out"
chmod +x "$work/$out"
mkdir -p dist
mv "$work/$out" dist/
(cd dist && sha256sum "$out" > "$out.sha256")
echo "Built dist/$out"
