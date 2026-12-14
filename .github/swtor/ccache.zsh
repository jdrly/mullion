#!/bin/zsh
emulate -L zsh
setopt err_exit pipe_fail no_unset

ci_ccache=$PWD/toolchains/ccache/ccache

sh_quote() {
  local s=$1
  printf "'%s'" "${s//\'/\'\\\'\'}"
}

sha256_stdin() {
  if (( $+commands[shasum] )); then
    shasum -a 256 | cut -d' ' -f1
  else
    sha256sum | cut -d' ' -f1
  fi
}

ccache_disabled() {
  (( $+CCACHE_DISABLE )) || [[ ${MULLION_NO_CCACHE:-0} == 1 ]]
}

resolve_local_ccache() {
  if (( $+commands[ccache] )); then
    print -r -- "$commands[ccache]"
  elif [[ -x $ci_ccache ]]; then
    print -r -- "$ci_ccache"
  fi
}

setup() {
  local ccache=$ci_ccache
  if [[ ! -x $ccache ]]; then
    print -u2 "ccache.zsh: pinned CI ccache not found at $ccache"
    exit 1
  fi
  if (( $# < 2 )); then
    print -u2 "usage: ccache.zsh setup <name> <cross file>..."
    exit 2
  fi
  local name=$1 links=$RUNNER_TEMP/ccache-links cc id
  shift
  local -a compilers
  compilers=(${(f)"$(sed -n -E "s/^(c|cpp) = '([^']+)'.*/\2/p" "$@" | LC_ALL=C sort -u)"})
  if (( ${#compilers} < 2 )); then
    print -u2 "ccache.zsh: no c and cpp compiler in $*"
    exit 1
  fi
  for cc in $compilers; do
    if (( ! $+commands[$cc] )); then
      print -u2 "ccache.zsh: $cc is not on PATH"
      exit 1
    fi
  done
  "$ccache" --version | head -1
  {
    xcodebuild -version | tr '\n' ' '
    print
    print -r -- "cc: $(/usr/bin/cc --version | head -1)"
    print -r -- "floor ${MACOSX_DEPLOYMENT_TARGET:-?}"
    print -r -- "llvm-mingw ${LLVM_MINGW_VERSION:-?}"
    for cc in $compilers; do print -r -- "$cc -> ${commands[$cc]:A}: $($cc --version | head -1)"; done
  } >"$RUNNER_TEMP/ccache-toolchain.txt"
  cat "$RUNNER_TEMP/ccache-toolchain.txt"
  id=$(sha256_stdin <"$RUNNER_TEMP/ccache-toolchain.txt" | cut -c1-16)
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
  print -r -- "${ccache:h}" >>"$GITHUB_PATH"
  {
    print -r -- "prefix=ccache-$name-$id-"
    print -r -- "key=ccache-$name-$id-$COMMIT"
  } >>"$GITHUB_OUTPUT"
  print -r -- "cache key: ccache-$name-$id-$COMMIT"
}

local_setup() {
  if ccache_disabled; then
    return 0
  fi

  local ccache
  ccache=$(resolve_local_ccache)
  if [[ -z $ccache ]]; then
    print -u2 "ccache.zsh: ccache not found on PATH; continuing without compiler cache"
    return 0
  fi

  local cache_base=${MULLION_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/mullion}
  local cache_dir=${CCACHE_DIR:-$cache_base/ccache}
  local links=${CCACHE_LINKS:-$cache_base/ccache-links}
  local maxsize=${CCACHE_MAXSIZE:-10G}
  local sloppiness=${CCACHE_SLOPPINESS:-time_macros}
  local compilercheck=${CCACHE_COMPILERCHECK:-%compiler% --version}

  mkdir -p "$cache_dir" "$links"

  local -a cross_files compilers unique_compilers
  if (( $# )); then
    cross_files=("$@")
  else
    cross_files=(build-*.txt(N))
  fi

  local f
  for f in $cross_files; do
    if [[ ! -r $f ]]; then
      print -u2 "ccache.zsh: cross file not readable: $f"
      exit 1
    fi
  done

  if (( ${#cross_files} )); then
    compilers+=(${(f)"$(sed -n -E "s/^(c|cpp) = '([^']+)'.*/\2/p" "${cross_files[@]}" | LC_ALL=C sort -u)"})
  fi
  compilers+=(clang clang++ cc c++ gcc g++)
  unique_compilers=(${(u)compilers})

  local cc d cand link tmp_link
  local -a clean_path
  for d in $path; do
    [[ -n $d && $d != "$links" ]] && clean_path+=("$d")
  done

  for cc in $unique_compilers; do
    [[ -n $cc ]] || continue
    for d in $clean_path; do
      cand=$d/$cc
      if [[ -x $cand && ! -d $cand && ${cand:A} != ${ccache:A} ]]; then
        tmp_link="$links/.${cc}.$$"
        ln -sf "$ccache" "$tmp_link"
        mv -f "$tmp_link" "$links/$cc"
        break
      fi
    done
  done

  for link in "$links"/*(N@); do
    if [[ ! -e $link ]]; then
      rm -f "$link"
    fi
  done

  local q_links
  q_links=$(sh_quote "$links")
  print -r -- "export MULLION_CACHE_DIR=$(sh_quote "$cache_base")"
  print -r -- "export CCACHE_DIR=$(sh_quote "$cache_dir")"
  print -r -- "export CCACHE_MAXSIZE=$(sh_quote "$maxsize")"
  print -r -- "export CCACHE_BASEDIR=$(sh_quote "$PWD")"
  print -r -- "export CCACHE_NOHASHDIR=true"
  print -r -- "export CCACHE_SLOPPINESS=$(sh_quote "$sloppiness")"
  print -r -- "export CCACHE_COMPILERCHECK=$(sh_quote "$compilercheck")"
  print -r -- "export CCACHE_LINKS=$q_links"
  print -r -- "case \":\$PATH:\" in *:$q_links:*) ;; *) export PATH=$q_links:\"\$PATH\" ;; esac"
}

stats() {
  local ccache
  if [[ -x $ci_ccache ]]; then
    ccache=$ci_ccache
  else
    ccache=$(resolve_local_ccache)
  fi
  if [[ -z $ccache ]]; then
    print -u2 "ccache.zsh: ccache not found at $ci_ccache or on PATH"
    exit 1
  fi
  local log cache_dir
  cache_dir=${CCACHE_DIR:-${MULLION_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/mullion}/ccache}
  print -r -- "cores: $(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || print ?)"
  if [[ -n ${CCACHE_STATSLOG:-} ]]; then
    for log in ${CCACHE_STATSLOG%.log}*.log(N); do
      print -r -- "${log:t}:"
      CCACHE_STATSLOG=$log "$ccache" --show-log-stats --verbose
    done
  else
    CCACHE_DIR=$cache_dir "$ccache" --show-stats
  fi
  if [[ -d $cache_dir ]]; then
    du -sh "$cache_dir"
  fi
}

case ${1:-} in
  setup | stats) "$@" ;;
  local) shift; local_setup "$@" ;;
  *)
    print -u2 "usage: ccache.zsh setup <name> <cross file>... | local [cross file...] | stats"
    exit 2
    ;;
esac
