#!/bin/bash
set -euo pipefail
: "${PREFIX:?}" "${RUNNER_TEMP:?}"
brew install mingw-w64 ninja
python3 -m venv "$RUNNER_TEMP/pe-venv"
source "$RUNNER_TEMP/pe-venv/bin/activate"
pip install meson
work=$(mktemp -d "$RUNNER_TEMP/pe.XXXXXX")
mkdir -p "$work/wine" "$PREFIX/licenses"
cp LICENSE LICENSE.OLD "$PREFIX/licenses/"
curl -fsSL --retry 3 https://github.com/3Shain/wine/releases/download/v8.16-3shain/wine.tar.gz -o "$work/wine.tar.gz"
shasum -a 256 "$work/wine.tar.gz" > "$PREFIX/build-inputs.txt"
tar -xzf "$work/wine.tar.gz" -C "$work/wine"
for bits in 64 32; do
  meson setup "$work/build$bits" --cross-file "build-win$bits.txt" --buildtype release \
    -Dpe_only=true -Dwine_builtin_dll=true -Dwine_install_path="$work/wine" --prefix "$work/install" --strip
  meson install -C "$work/build$bits"
done
for arch in i386 x86_64; do
  mkdir -p "$PREFIX/$arch-windows"
  for dll in d3d10core d3d11 dxgi winemetal; do
    file="$work/install/$arch-windows/$dll.dll"
    if [[ $arch == i386 ]]; then file "$file" | grep 'PE32 executable'; else file "$file" | grep 'PE32+ executable'; fi
    cp "$file" "$PREFIX/$arch-windows/"
  done
done
