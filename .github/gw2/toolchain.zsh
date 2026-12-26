#!/bin/zsh
# The toolchains of my arm64 CI (.github/workflows/swtor-arm64.yml), taken from jdrly/dxmt's
# .github/gw2/toolchain.zsh. The workflow caches each one under its version, so this runs only on a
# cache miss.
#
#   toolchain.zsh fetch <url> <sha256> <dir> [<tar argument>...]
#       download <url>, check its SHA-256 and unpack it into <dir>
#   toolchain.zsh llvm <prefix>
#       build LLVM $LLVM_VERSION (source checked against $LLVM_SHA256) for arm64 macOS
#       $MACOSX_DEPLOYMENT_TARGET, install it into <prefix> and put its license beside it as
#       LICENSE-LLVM.txt, for the archive's NOTICES
#
# The LLVM airconv links into winemetal.so: static libraries only, no tools, no targets, no zlib,
# zstd, libxml2 or terminfo, and assertions off, since one in the converter would end the game.
emulate -L zsh
setopt err_exit pipe_fail no_unset

fetch() {
  local url=$1 sha=$2 dir=$3 file=$RUNNER_TEMP/${1:t}
  shift 3
  curl -fsSL --retry 3 -o "$file" "$url"
  print -r -- "$sha  $file" | shasum -a 256 -c
  mkdir -p "$dir"
  tar -xf "$file" -C "$dir" "$@"
  rm "$file"
}

llvm() {
  local prefix=${1:A} name=llvm-project-$LLVM_VERSION.src build=$RUNNER_TEMP/llvm-build
  fetch "https://github.com/llvm/llvm-project/releases/download/llvmorg-$LLVM_VERSION/$name.tar.xz" \
    "$LLVM_SHA256" "$RUNNER_TEMP" "$name/llvm" "$name/cmake"
  cmake -G Ninja -S "$RUNNER_TEMP/$name/llvm" -B "$build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" \
    -DCMAKE_CXX_FLAGS=-D_LIBCPP_KEEP_TRANSITIVE_INCLUDES_LLVM23 \
    -DLLVM_HOST_TRIPLE=arm64-apple-darwin \
    -DLLVM_TARGETS_TO_BUILD= \
    -DLLVM_ENABLE_ASSERTIONS=Off \
    -DLLVM_ENABLE_ZLIB=Off \
    -DLLVM_ENABLE_ZSTD=Off \
    -DLLVM_ENABLE_LIBXML2=Off \
    -DLLVM_ENABLE_TERMINFO=Off \
    -DLLVM_BUILD_TOOLS=Off \
    -DLLVM_INCLUDE_BENCHMARKS=Off \
    -DLLVM_INCLUDE_EXAMPLES=Off \
    -DLLVM_INCLUDE_TESTS=Off
  cmake --build "$build"
  cmake --install "$build"
  cp "$RUNNER_TEMP/$name/llvm/LICENSE.TXT" "$prefix/LICENSE-LLVM.txt"
}

case ${1:-} in
  fetch | llvm) "$@" ;;
  *) print -u2 "usage: toolchain.zsh fetch <url> <sha256> <dir> [<tar argument>...] | llvm <prefix>"; exit 2 ;;
esac
