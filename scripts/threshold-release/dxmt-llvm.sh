# Sourced by build.sh for DXMT: the static LLVM 15 that DXMT's shader converter links.
# The release workflow caches the prefix under a key that hashes this file, so any
# change here builds LLVM again. A cached prefix is used only if its stamp names this
# file's hash and the architecture; build-inputs.txt records which LLVM a release used.
build_dxmt_llvm() {
  local prefix=$1 recipe architecture=x86_64 cross='' tablegen='' prebuilt_url='' prebuilt_sha256=''
  if [[ "$PLATFORM" == macos-arm64 ]]; then
    architecture=arm64
    prebuilt_url="${THRESHOLD_LLVM_ARM64_URL:-}"
    prebuilt_sha256="${THRESHOLD_LLVM_ARM64_SHA256:-}"
  else
    prebuilt_url="${THRESHOLD_LLVM_X86_64_URL:-}"
    prebuilt_sha256="${THRESHOLD_LLVM_X86_64_SHA256:-}"
  fi
  recipe="$(shasum -a 256 "${BASH_SOURCE[0]}" | cut -d ' ' -f 1) $architecture"
  if [[ -f "$prefix/threshold-llvm.txt" && "$(sed -n 1p "$prefix/threshold-llvm.txt")" == "$recipe" ]]; then
    printf 'llvm cached %s\n' "$(sed -n 2p "$prefix/threshold-llvm.txt")" >> "$PREFIX/build-inputs.txt"
    return
  fi
  rm -rf "$prefix"
  if [[ -n "$prebuilt_url" && -n "$prebuilt_sha256" ]]; then
    local archive="$work/llvm-prebuilt-$architecture.tar"
    curl --fail --location --retry 3 "$prebuilt_url" -o "$archive"
    local actual_sha256
    actual_sha256="$(shasum -a 256 "$archive" | cut -d ' ' -f 1)"
    if [[ "$actual_sha256" != "$prebuilt_sha256" ]]; then
      echo "Prebuilt LLVM SHA-256 mismatch: expected $prebuilt_sha256, got $actual_sha256" >&2
      exit 1
    fi
    mkdir -p "$prefix"
    tar -xf "$archive" -C "$prefix"
    lipo "$prefix/lib/libLLVMCore.a" -verify_arch "$architecture"
    printf '%s\nprebuilt %s %s\n' "$recipe" "$prebuilt_url" "$prebuilt_sha256" > "$prefix/threshold-llvm.txt"
    printf 'llvm prebuilt %s %s\n' "$prebuilt_url" "$prebuilt_sha256" >> "$PREFIX/build-inputs.txt"
    if [[ -n "${GITHUB_OUTPUT:-}" ]]; then echo llvm-ready=true >> "$GITHUB_OUTPUT"; fi
    return
  fi
  clone_input https://github.com/llvm/llvm-project.git llvmorg-15.0.7 "$work/llvm-source"
  if [[ "$(uname -m)" != "$architecture" ]]; then
    # Cross-building: LLVM runs llvm-tblgen during its build, so build that one tool
    # for this runner first, then the libraries for the target architecture only.
    cmake -S "$work/llvm-source/llvm" -B "$work/llvm-tblgen-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DLLVM_TARGETS_TO_BUILD= -DLLVM_ENABLE_ZSTD=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF \
      -DCMAKE_CXX_FLAGS=-D_LIBCPP_KEEP_TRANSITIVE_INCLUDES_LLVM23
    cmake --build "$work/llvm-tblgen-build" --parallel 3 --target llvm-tblgen
    tablegen="$work/llvm-tblgen-build/bin/llvm-tblgen"
    cross="$architecture"
  fi
  cmake -S "$work/llvm-source/llvm" -B "$work/llvm-build" -G Ninja \
    ${cross:+-DCMAKE_OSX_ARCHITECTURES="$cross" -DLLVM_HOST_TRIPLE="$cross-apple-darwin"} \
    ${tablegen:+-DLLVM_TABLEGEN="$tablegen"} \
    -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_BUILD_TYPE=Release \
    -DLLVM_ENABLE_ASSERTIONS=ON -DLLVM_ENABLE_ZSTD=OFF -DLLVM_TARGETS_TO_BUILD= \
    -DLLVM_BUILD_TOOLS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF \
    -DCMAKE_CXX_FLAGS=-D_LIBCPP_KEEP_TRANSITIVE_INCLUDES_LLVM23
  cmake --build "$work/llvm-build" --parallel 3
  cmake --install "$work/llvm-build"
  lipo "$prefix/lib/libLLVMCore.a" -verify_arch "$architecture"
  printf '%s\n%s %s\n' "$recipe" https://github.com/llvm/llvm-project "$(git -C "$work/llvm-source" rev-parse HEAD)" \
    > "$prefix/threshold-llvm.txt"
  # Tells the workflow the prefix is complete and may be cached.
  if [[ -n "${GITHUB_OUTPUT:-}" ]]; then echo llvm-ready=true >> "$GITHUB_OUTPUT"; fi
}
