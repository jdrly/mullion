#!/bin/zsh
# The toolchains of the fork's CI (.github/workflows/swtor.yml), taken from jdrly/dxmt's
# .github/gw2/toolchain.zsh. The workflow caches each one under its version, so this runs only on a
# cache miss.
#
#   toolchain.zsh fetch <url> <sha256> <dir> [<tar argument>...]
#       download <url>, check its SHA-256 and unpack it into <dir>
#   toolchain.zsh llvm <prefix>
#       build LLVM $LLVM_VERSION (source checked against $LLVM_SHA256) for x86_64 macOS
#       $MACOSX_DEPLOYMENT_TARGET and install it into <prefix>
#
# The LLVM airconv links: static libraries only, no tools, no targets, no zlib, zstd, libxml2 or
# terminfo, and assertions off. Upstream's CI builds it with assertions on, and an assertion in the
# converter of a release build ends the game.
emulate -R zsh
setopt err_exit pipe_fail no_unset

script_root=${0:A:h:h:h}
cache_root=${MULLION_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/mullion}
lock_timeout=${MULLION_LOCK_TIMEOUT:-2400}
typeset -ga held_locks=()
typeset -ga temp_paths=()

cleanup() {
  local p
  for p in "${temp_paths[@]}"; do
    if [[ -n $p ]]; then
      rm -rf "$p"
    fi
  done
  for p in "${held_locks[@]}"; do
    if [[ -n $p ]]; then
      rm -rf "$p"
    fi
  done
  temp_paths=()
  held_locks=()
}

TRAPZERR() { cleanup }
zshexit() { cleanup }
TRAPINT() { cleanup; exit 130 }
TRAPTERM() { cleanup; exit 143 }

sha256_check() {
  local sha=$1 file=$2
  if (( $+commands[shasum] )); then
    print -r -- "$sha  $file" | shasum -a 256 -c
  else
    print -r -- "$sha  $file" | sha256sum -c
  fi
}

sha256_verify_quiet() {
  local sha=$1 file=$2
  [[ -f $file ]] || return 1
  if (( $+commands[shasum] )); then
    print -r -- "$sha  $file" | shasum -a 256 -c >/dev/null 2>&1
  else
    print -r -- "$sha  $file" | sha256sum -c >/dev/null 2>&1
  fi
}

acquire_lock() {
  local lockdir=$1
  local start=$SECONDS owner="" missing_since=-1 stale_tmp
  mkdir -p "${lockdir:h}"
  while true; do
    if mkdir "$lockdir" 2>/dev/null; then
      print -r -- "$$" >"$lockdir/pid"
      held_locks+=("$lockdir")
      return 0
    fi
    if [[ -f "$lockdir/pid" ]]; then
      missing_since=-1
      owner=$(<"$lockdir/pid" 2>/dev/null || true)
      if [[ $owner == <-> ]] && ! kill -0 "$owner" 2>/dev/null; then
        sleep 0.2
        if [[ -f "$lockdir/pid" && $(<"$lockdir/pid" 2>/dev/null || true) == "$owner" ]]; then
          stale_tmp="${lockdir}.stale.$$"
          if mv "$lockdir" "$stale_tmp" 2>/dev/null; then
            rm -rf "$stale_tmp"
            continue
          fi
        fi
      fi
    else
      if (( missing_since < 0 )); then
        missing_since=$SECONDS
      elif (( SECONDS - missing_since >= 5 )); then
        rmdir "$lockdir" 2>/dev/null || true
        missing_since=-1
        continue
      fi
    fi
    if (( SECONDS - start >= lock_timeout )); then
      print -u2 "toolchain.zsh: timed out waiting for lock $lockdir (owner pid ${owner:-unknown})"
      exit 1
    fi
    sleep 1
  done
}

release_lock() {
  local lockdir=$1
  rm -rf "$lockdir"
  held_locks=(${held_locks:#${(b)lockdir}})
}

read_pin() {
  local key=$1 val=""
  if (( ${(P)+key} )); then
    print -r -- "${(P)key}"
    return 0
  fi
  local wf=$script_root/.github/workflows/swtor.yml
  if [[ -r $wf ]]; then
    val=$(sed -n -E "s/^[[:space:]]*${key}:[[:space:]]*\"?([^\"#[:space:]]+)\"?.*/\1/p" "$wf" | head -1)
  fi
  if [[ -z $val ]]; then
    print -u2 "toolchain.zsh: missing required variable $key"
    exit 1
  fi
  print -r -- "$val"
}

download_cached() {
  local url=$1 sha=${2:l}
  if [[ ! $sha =~ ^[0-9a-f]{64}$ ]]; then
    print -u2 "toolchain.zsh: invalid sha256: $sha"
    exit 2
  fi
  local fname=${url:t}
  local dl_dir="$cache_root/downloads/$sha"
  local cached="$dl_dir/$fname"
  local lock="$cache_root/downloads/$sha.lock"
  local tmp_file

  acquire_lock "$lock"
  mkdir -p "$dl_dir"
  if ! sha256_verify_quiet "$sha" "$cached"; then
    tmp_file="$dl_dir/.${fname}.tmp.$$"
    temp_paths+=("$tmp_file")
    curl -fsSL --retry 3 -o "$tmp_file" "$url"
    sha256_check "$sha" "$tmp_file" >&2
    mv -f "$tmp_file" "$cached"
    temp_paths=(${temp_paths:#${(b)tmp_file}})
  fi
  release_lock "$lock"
  REPLY=$cached
}

fetch() {
  if (( $# < 3 )); then
    print -u2 "usage: toolchain.zsh fetch <url> <sha256> <dir> [<tar argument>...]"
    exit 2
  fi
  local url=$1 sha=$2 dir=$3 cached
  shift 3
  download_cached "$url" "$sha"
  cached=$REPLY
  mkdir -p "$dir"
  tar -xf "$cached" -C "$dir" "$@"
}

llvm() {
  if (( $# < 1 )); then
    print -u2 "usage: toolchain.zsh llvm <prefix>"
    exit 2
  fi
  local prefix=${1:A}
  local llvm_ver llvm_sha deploy_target workdir own_workdir=0
  llvm_ver=$(read_pin LLVM_VERSION)
  llvm_sha=$(read_pin LLVM_SHA256)
  deploy_target=$(read_pin MACOSX_DEPLOYMENT_TARGET)
  if [[ -n ${RUNNER_TEMP:-} ]]; then
    workdir=$RUNNER_TEMP
  else
    workdir=$(mktemp -d "${TMPDIR:-/tmp}/mullion-llvm.XXXXXX")
    temp_paths+=("$workdir")
    own_workdir=1
  fi
  local name=llvm-project-$llvm_ver.src
  fetch "https://github.com/llvm/llvm-project/releases/download/llvmorg-$llvm_ver/$name.tar.xz" \
    "$llvm_sha" "$workdir" "$name/llvm" "$name/cmake"
  cmake -G Ninja -S "$workdir/$name/llvm" -B "$workdir/llvm-build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_OSX_ARCHITECTURES=x86_64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$deploy_target" \
    -DCMAKE_CXX_FLAGS=-D_LIBCPP_KEEP_TRANSITIVE_INCLUDES_LLVM23 \
    -DLLVM_HOST_TRIPLE=x86_64-apple-darwin \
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
  cmake --build "$workdir/llvm-build"
  cmake --install "$workdir/llvm-build"
  if (( own_workdir )); then
    rm -rf "$workdir"
    temp_paths=(${temp_paths:#${(b)workdir}})
  fi
}

ensure() {
  local kind=${1:-}
  local dest lock stage ver sha target build_num
  case $kind in
    wine)
      ver=$(read_pin WINE_VERSION)
      sha=$(read_pin WINE_SHA256)
      dest="$cache_root/deps/wine-${ver}-${sha[1,12]}"
      ;;
    llvm-mingw)
      ver=$(read_pin LLVM_MINGW_VERSION)
      sha=$(read_pin LLVM_MINGW_SHA256)
      dest="$cache_root/deps/llvm-mingw-${ver}-${sha[1,12]}"
      ;;
    llvm)
      ver=$(read_pin LLVM_VERSION)
      target="x86_64-macos$(read_pin MACOSX_DEPLOYMENT_TARGET)"
      build_num=$(read_pin LLVM_BUILD)
      dest="$cache_root/deps/llvm-${ver}-${target}-b${build_num}"
      ;;
    *)
      print -u2 "usage: toolchain.zsh ensure <wine|llvm-mingw|llvm>"
      exit 2
      ;;
  esac

  lock="${dest}.lock"
  acquire_lock "$lock"
  if [[ ! -f "$dest/.ready" ]]; then
    stage="${dest}.tmp.$$"
    temp_paths+=("$stage")
    rm -rf "$stage"
    case $kind in
      wine)
        fetch "https://github.com/3Shain/wine/releases/download/$ver/wine.tar.gz" "$sha" "$stage"
        ;;
      llvm-mingw)
        fetch "https://github.com/mstorsjo/llvm-mingw/releases/download/$ver/llvm-mingw-$ver-ucrt-macos-universal.tar.xz" \
          "$sha" "$stage" --strip-components 1
        ;;
      llvm)
        llvm "$stage"
        ;;
    esac
    print -r -- "$kind" >"$stage/.ready"
    rm -rf "$dest"
    mv "$stage" "$dest"
    temp_paths=(${temp_paths:#${(b)stage}})
  fi
  release_lock "$lock"
  print -r -- "$dest"
}

sanitize_name() {
  local raw=$1
  raw=${raw#https://}
  raw=${raw#http://}
  raw=${raw#ssh://}
  raw=${raw%.git}
  raw=${raw//[^A-Za-z0-9._-]/-}
  raw=${raw##[-.]}
  if [[ -z $raw || $raw == "." || $raw == ".." ]]; then
    print -u2 "toolchain.zsh: invalid mirror name: $1"
    exit 2
  fi
  print -r -- "$raw"
}

mirror_into() {
  local no_fetch=0 url="" name=""
  while (( $# )); do
    case $1 in
      --no-fetch) no_fetch=1 ;;
      *)
        if [[ -z $url ]]; then
          url=$1
        elif [[ -z $name ]]; then
          name=$1
        else
          print -u2 "usage: toolchain.zsh mirror [--no-fetch] <url> [<name>]"
          exit 2
        fi
        ;;
    esac
    shift
  done
  if [[ -z $url ]]; then
    print -u2 "usage: toolchain.zsh mirror [--no-fetch] <url> [<name>]"
    exit 2
  fi
  if [[ -z $name ]]; then
    name=$(sanitize_name "${url:t}")
  else
    name=$(sanitize_name "$name")
  fi
  local dest="$cache_root/mirrors/${name}.git"
  local lock="${dest}.lock" stage

  acquire_lock "$lock"
  if [[ ! -d "$dest/objects" ]]; then
    stage="${dest}.tmp.$$"
    temp_paths+=("$stage")
    rm -rf "$stage"
    git clone --mirror "$url" "$stage" >&2
    rm -rf "$dest"
    mv "$stage" "$dest"
    temp_paths=(${temp_paths:#${(b)stage}})
  elif (( ! no_fetch )); then
    git -C "$dest" remote update --prune >&2
  fi
  release_lock "$lock"
  REPLY=$dest
}

mirror() {
  mirror_into "$@"
  print -r -- "$REPLY"
}

clone_mirrored() {
  if (( $# < 2 )); then
    print -u2 "usage: toolchain.zsh clone <url> <dest> [<git clone arg>...]"
    exit 2
  fi
  local url=$1 dest=$2 mirror_dir
  shift 2
  mirror_into "$url"
  mirror_dir=$REPLY
  git clone --reference-if-able "$mirror_dir" "$@" "$url" "$dest"
}

submodules() {
  local no_fetch=0
  while (( $# )); do
    case $1 in
      --no-fetch) no_fetch=1 ;;
      *) print -u2 "usage: toolchain.zsh submodules [--no-fetch]"; exit 2 ;;
    esac
    shift
  done
  if [[ ! -f .gitmodules ]]; then
    return 0
  fi
  local line key sub_name sub_path sub_url mirror_dir recorded_sha current_sha
  local -a mirror_args ref_args
  if (( no_fetch )); then
    mirror_args=(--no-fetch)
  fi
  for line in ${(f)"$(git config --file .gitmodules --get-regexp '^submodule\..*\.path$')"}; do
    key=${line%% *}
    sub_path=${line#* }
    sub_name=${key#submodule.}
    sub_name=${sub_name%.path}
    sub_url=$(git config --file .gitmodules --get "submodule.${sub_name}.url")
    mirror_into "${mirror_args[@]}" "$sub_url" "$sub_name"
    mirror_dir=$REPLY
    recorded_sha=$(git ls-tree HEAD -- "$sub_path" | awk '$2 == "commit" { print $3 }')
    if [[ ! -e "$sub_path/.git" ]]; then
      ref_args=()
      if [[ -d "$mirror_dir/objects" ]]; then
        ref_args=(--reference "$mirror_dir")
      fi
      git submodule update --init "${ref_args[@]}" -- "$sub_path"
    elif [[ -n $recorded_sha ]]; then
      if ! git -C "$sub_path" diff --quiet HEAD || ! git -C "$sub_path" diff --cached --quiet HEAD; then
        print -u2 "toolchain.zsh: submodule $sub_path has uncommitted changes; refusing to overwrite"
        exit 1
      fi
      current_sha=$(git -C "$sub_path" rev-parse HEAD 2>/dev/null || true)
      if [[ $current_sha == "$recorded_sha" ]]; then
        continue
      fi
      if ! git -C "$sub_path" cat-file -e "$recorded_sha^{commit}" 2>/dev/null; then
        git -C "$sub_path" fetch "$mirror_dir" "$recorded_sha" 2>/dev/null || git -C "$sub_path" fetch origin "$recorded_sha"
      fi
      git -C "$sub_path" update-index --refresh -q || true
      git -C "$sub_path" read-tree --reset -u "$recorded_sha"
      git -C "$sub_path" update-ref --no-deref HEAD "$recorded_sha"
    fi
  done
}

case ${1:-} in
  fetch | llvm | ensure | mirror | submodules) "$@" ;;
  clone) shift; clone_mirrored "$@" ;;
  *)
    print -u2 "usage: toolchain.zsh fetch <url> <sha256> <dir> [<tar argument>...] | llvm <prefix> | ensure <wine|llvm-mingw|llvm> | mirror [--no-fetch] <url> [<name>] | clone <url> <dest> [<git clone arg>...] | submodules [--no-fetch]"
    exit 2
    ;;
esac
