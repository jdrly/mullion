#!/bin/zsh
# ccache for the two trees of my GW2 CI (.github/workflows/gw2.yml), taken from jdrly/dxmt's
# .github/gw2/ccache.zsh (its ADR 0016 has the measurements).
#
#   ccache.zsh setup <cross file>...
#       puts the pinned toolchains/ccache/ccache in front of the C and C++ compilers the cross files
#       name (a directory of links, $CCACHE_LINKS, which the Build step puts ahead of PATH), writes
#       ccache's settings to $GITHUB_ENV, its directory to $GITHUB_PATH and the cache's keys to
#       $GITHUB_OUTPUT (prefix, key)
#   ccache.zsh stats
#       print this run's hits and misses for each tree and the cache's size. The trees log to
#       $CCACHE_STATSLOG without .log, then -<tree>.log
#
# A cache is valid for one toolchain: Xcode and its clang, the macOS floor, the llvm-mingw pin and
# the cross compilers, each by its resolved path (from the checkout, which isn't in the same place on
# every runner) and version line. A hash of that text is in the cache's key and, as
# CCACHE_COMPILERCHECK, in every object's hash. ccache's own check is the size and time of the file
# it runs, which here is llvm-mingw's wrapper script or Apple's /usr/bin shim, and neither changes
# when the compiler behind it does.
emulate -L zsh
setopt err_exit pipe_fail no_unset

ccache=$PWD/toolchains/ccache/ccache
[[ -x $ccache ]] || { print -u2 "ccache.zsh: no $ccache"; exit 1 }

setup() {
  local links=$RUNNER_TEMP/ccache-links text=$RUNNER_TEMP/ccache-toolchain.txt cc id
  local -a compilers
  compilers=(${(f)"$(sed -n -E "s/^(c|cpp) = '([^']+)'.*/\2/p" "$@" | LC_ALL=C sort -u)"})
  (( ${#compilers} >= 2 )) || { print -u2 "ccache.zsh: no c and cpp compiler in $*"; exit 1 }
  for cc in $compilers; do
    (( $+commands[$cc] )) || { print -u2 "ccache.zsh: $cc is not on PATH"; exit 1 }
  done
  {
    xcodebuild -version | tr '\n' ' '
    print
    print -r -- "cc: $(/usr/bin/cc --version | head -1)"
    print -r -- "floor $MACOSX_DEPLOYMENT_TARGET"
    print -r -- "llvm-mingw $LLVM_MINGW_VERSION"
    for cc in $compilers; do print -r -- "$cc -> ${${commands[$cc]:A}#${PWD:A}/}: $($cc --version | head -1)"; done
  } >"$text"
  cat "$text"
  id=$(shasum -a 256 <"$text" | cut -c1-16)
  rm -rf "$links"
  mkdir -p "$links"
  for cc in $compilers; do ln -s "$ccache" "$links/$cc"; done
  {
    print -r -- "CCACHE_DIR=$RUNNER_TEMP/ccache"
    print -r -- "CCACHE_MAXSIZE=400M"
    print -r -- "CCACHE_SLOPPINESS=time_macros"
    print -r -- "CCACHE_COMPILERCHECK=string:$id"
    print -r -- "CCACHE_STATSLOG=$RUNNER_TEMP/ccache-stats.log"
    print -r -- "CCACHE_LINKS=$links"
  } >>"$GITHUB_ENV"
  # meson finds ccache on PATH by itself for the build machine's compilers (airconv, winemetal.so)
  print -r -- "${ccache:h}" >>"$GITHUB_PATH"
  {
    print -r -- "prefix=gw2-ccache-$id-"
    print -r -- "key=gw2-ccache-$id-$COMMIT"
  } >>"$GITHUB_OUTPUT"
}

stats() {
  local log
  for log in ${CCACHE_STATSLOG%.log}*.log(N); do
    print -r -- "${log:t}:"
    CCACHE_STATSLOG=$log "$ccache" --show-log-stats --verbose
  done
  [[ ! -d $CCACHE_DIR ]] || du -sh "$CCACHE_DIR"
}

case ${1:-} in
  setup | stats) "$@" ;;
  *) print -u2 "usage: ccache.zsh setup <cross file>... | stats"; exit 2 ;;
esac
