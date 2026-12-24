#!/usr/bin/env bash
set -euo pipefail

ROOT=$(git rev-parse --show-toplevel 2>/dev/null || pwd)
cd "$ROOT"

BASE_REF="origin/swtor-on-mac"
BASE_EXPLICIT=0
DRY_RUN=0
MESON_DIR=""
TESTS=""
LIST_PORTABLE=0
JOBS="${MULLION_VERIFY_JOBS:-}"
SCOPES=()

usage() {
  cat <<'EOF'
usage: tools/verify.sh [--scope auto|<area>[,<area>...]|full] [--base <ref>] [--dry-run] [--jobs <n>] [--meson <dir>]
       tools/verify.sh --tests portable|<test>[,<test>...] [--dry-run] [--jobs <n>]
       tools/verify.sh --list-portable

areas:
  auto     classify git diff against --base (+ unstaged/staged/untracked) into touched areas (default)
  docs     fast markdown/docs check (<1 s, skips all builds)
  ci       actionlint, zsh -n, bash -n, shellcheck -S warning, py_compile, the break runner's tests, bash 3.2 build-macos check
  airconv  High-path codegen warning, host_codegen_id, host_denorm (+ meson converter tests on macOS)
  d3d12    applicable portable host C/C++ tests via shared ccache (+ Mac-run notice for GPU/Metal paths)
  tests    touched host/unit tests via shared ccache (transitive header graph, falls back to full host suite)
  full     ci + airconv + all portable host C/C++ and Python tests (+ --meson host tests if given)

--tests runs only the named portable host tests, or all of them, and fails on one it would otherwise skip.
EOF
}

detect_jobs() {
  local n=4
  if command -v nproc >/dev/null 2>&1; then
    n=$(nproc)
  elif command -v sysctl >/dev/null 2>&1; then
    n=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
  fi
  if [ "$n" -gt 4 ]; then
    n=4
  elif [ "$n" -lt 1 ]; then
    n=1
  fi
  printf '%s\n' "$n"
}

add_scopes() {
  local raw=$1 item
  local IFS=,
  for item in $raw; do
    case "$item" in
      auto|docs|ci|airconv|d3d12|tests|full)
        SCOPES+=("$item")
        ;;
      *)
        printf 'verify.sh: unknown scope: %s\n' "$item" >&2
        usage >&2
        exit 2
        ;;
    esac
  done
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --scope)
      [ "$#" -ge 2 ] || { printf 'verify.sh: --scope requires an argument\n' >&2; exit 2; }
      add_scopes "$2"
      shift 2
      ;;
    --scope=*)
      add_scopes "${1#--scope=}"
      shift
      ;;
    --base)
      [ "$#" -ge 2 ] || { printf 'verify.sh: --base requires an argument\n' >&2; exit 2; }
      BASE_REF="$2"
      BASE_EXPLICIT=1
      shift 2
      ;;
    --base=*)
      BASE_REF="${1#--base=}"
      BASE_EXPLICIT=1
      shift
      ;;
    --tests)
      [ "$#" -ge 2 ] && [ -n "$2" ] || { printf 'verify.sh: --tests requires an argument\n' >&2; exit 2; }
      TESTS="$2"
      shift 2
      ;;
    --list-portable)
      LIST_PORTABLE=1
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --jobs)
      [ "$#" -ge 2 ] || { printf 'verify.sh: --jobs requires an argument\n' >&2; exit 2; }
      JOBS="$2"
      shift 2
      ;;
    --jobs=*)
      JOBS="${1#--jobs=}"
      shift
      ;;
    --meson)
      [ "$#" -ge 2 ] || { printf 'verify.sh: --meson requires an argument\n' >&2; exit 2; }
      MESON_DIR="$2"
      shift 2
      ;;
    --meson=*)
      MESON_DIR="${1#--meson=}"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      printf 'verify.sh: unknown argument: %s\n' "$1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [ -n "$TESTS" ] && [ "${#SCOPES[@]}" -gt 0 ]; then
  printf 'verify.sh: --tests and --scope exclude each other\n' >&2
  exit 2
fi
if [ -z "$TESTS" ] && [ "${#SCOPES[@]}" -eq 0 ]; then
  SCOPES=(auto)
fi

if [ -z "$JOBS" ]; then
  JOBS=$(detect_jobs)
fi
case "$JOBS" in
  ''|*[!0-9]*|0)
    printf 'verify.sh: invalid --jobs value: %s\n' "$JOBS" >&2
    exit 2
    ;;
esac

TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/mullion-verify.XXXXXX")
cleanup() {
  rm -rf "$TMP_DIR"
}
trap cleanup EXIT

ALL_CPP_TESTS=(
  host_archive_draw
  host_cache_identity
  host_cache_prepare
  host_compile_key
  host_compression
  host_condition_variable
  host_denorm
  host_device_lines
  host_flight_cap
  host_format
  host_geometry_budget
  host_gpu_error
  host_hitch
  host_late_fence
  host_memory
  host_present_frames
  host_present_pacing
  host_present_wait
  host_ranges
  host_rc_self_move
  host_reset_in_flight
  host_session
  host_stats
  host_tessellation_fit
  host_window_lines
)

ALL_PY_TESTS=(
  host_codegen_id
  host_diag_profile
  host_install
  host_lock
  host_admission
  host_frames
)

if [ "$LIST_PORTABLE" -eq 1 ]; then
  printf '%s\n' "${ALL_CPP_TESTS[@]}" "${ALL_PY_TESTS[@]}"
  exit 0
fi

CHANGED_FILES=()
collect_changed_files() {
  local ref="$BASE_REF" mb=""
  if ! git rev-parse --verify --quiet "${ref}^{commit}" >/dev/null 2>&1; then
    if [ "$BASE_EXPLICIT" -eq 0 ] && git rev-parse --verify --quiet "swtor-on-mac^{commit}" >/dev/null 2>&1; then
      ref="swtor-on-mac"
    else
      printf 'verify.sh: cannot resolve base ref %s; falling back to full\n' "$ref" >&2
      return 1
    fi
  fi
  mb=$(git merge-base "$ref" HEAD 2>/dev/null) || return 1
  local list_file="$TMP_DIR/changed.txt"
  {
    git diff --name-only --no-renames "$mb" HEAD
    git diff --name-only --no-renames
    git diff --cached --name-only --no-renames
    git ls-files --others --exclude-standard
  } | awk 'NF && !seen[$0]++' | LC_ALL=C sort >"$list_file"
  while IFS= read -r f; do
    if [ -n "$f" ]; then
      CHANGED_FILES+=("$f")
    fi
  done <"$list_file"
  return 0
}

AREA_DOCS=0
AREA_CI=0
AREA_AIRCONV=0
AREA_D3D12=0
AREA_TESTS=0
AREA_FULL=0
AUTO_MODE=0
NEEDS_MAC_RUN=0

classify_auto() {
  AUTO_MODE=1
  if ! collect_changed_files; then
    AREA_FULL=1
    return 0
  fi
  if [ "${#CHANGED_FILES[@]}" -eq 0 ]; then
    AREA_DOCS=1
    return 0
  fi
  local f non_doc=0
  for f in "${CHANGED_FILES[@]}"; do
    case "$f" in
      *.md|docs/*)
        AREA_DOCS=1
        ;;
      .github/*|tools/*)
        non_doc=1
        AREA_CI=1
        case "$f" in
          tools/codegen_id.py) AREA_AIRCONV=1 ;;
          tools/frames.py|tools/mullion-diag) AREA_TESTS=1 ;;
        esac
        ;;
      src/airconv/*|libs/DXBCParser/*)
        non_doc=1
        AREA_AIRCONV=1
        NEEDS_MAC_RUN=1
        ;;
      src/d3d12/*|src/mullion/*|src/dxgi/*|src/winemetal/*|src/util/*|src/d3d11/*|src/d3d10/*|include/*)
        non_doc=1
        AREA_D3D12=1
        case "$f" in
          src/d3d12/*|src/dxgi/*|src/winemetal/*|src/d3d11/*|src/d3d10/*|include/*)
            NEEDS_MAC_RUN=1
            ;;
        esac
        ;;
      tests/*)
        non_doc=1
        AREA_TESTS=1
        case "$f" in
          tests/host/layer_apply.c|tests/host/texture_compression.c|tests/host/shader_store.c|tests/host/metal4_parts.c|tests/host/guard_static_ranges.cpp|tests/host/check_root_ranges.cpp|tests/host/converter_fixes.cpp|tests/host/shader_lines.cpp|tests/host/readerio_frame.cpp|tests/host/ray_dispatchers.cpp|tests/host/parse_shared.cpp|tests/host/coherent_version.cpp|tests/host/texel_forms.cpp|tests/host/tessellator.cpp|tests/host/dxbchash.cpp)
            NEEDS_MAC_RUN=1
            ;;
          tests/host/*|tests/swtor/*|tests/run.py)
            ;;
          *)
            NEEDS_MAC_RUN=1
            ;;
        esac
        ;;
      meson.build|meson.options|build-win64.txt|*/meson.build)
        non_doc=1
        AREA_FULL=1
        NEEDS_MAC_RUN=1
        ;;
      *)
        non_doc=1
        AREA_FULL=1
        ;;
    esac
  done
  if [ "$non_doc" -eq 1 ]; then
    AREA_DOCS=0
  fi
}

for s in ${SCOPES[@]+"${SCOPES[@]}"}; do
  case "$s" in
    auto) classify_auto ;;
    docs) AREA_DOCS=1 ;;
    ci) AREA_CI=1 ;;
    airconv) AREA_AIRCONV=1; NEEDS_MAC_RUN=1 ;;
    d3d12) AREA_D3D12=1; NEEDS_MAC_RUN=1 ;;
    tests) AREA_TESTS=1 ;;
    full) AREA_FULL=1 ;;
  esac
done

if [ "$AREA_FULL" -eq 1 ]; then
  AREA_CI=1
  AREA_AIRCONV=1
  AREA_D3D12=1
  AREA_TESTS=1
fi

SELECTED_CPP=()
SELECTED_PY=()

select_named_tests() {
  if [ "$TESTS" = portable ]; then
    SELECTED_CPP=("${ALL_CPP_TESTS[@]}")
    SELECTED_PY=("${ALL_PY_TESTS[@]}")
    return 0
  fi
  local names=() name t found
  IFS=, read -r -a names <<<"$TESTS"
  for name in "${names[@]}"; do
    found=0
    for t in "${ALL_CPP_TESTS[@]}"; do
      if [ "$t" = "$name" ]; then
        SELECTED_CPP+=("$t")
        found=1
      fi
    done
    for t in "${ALL_PY_TESTS[@]}"; do
      if [ "$t" = "$name" ]; then
        SELECTED_PY+=("$t")
        found=1
      fi
    done
    if [ "$found" -eq 0 ]; then
      printf 'verify.sh: no portable host test %s\n' "$name" >&2
      exit 2
    fi
  done
}

select_tests() {
  if [ "$AREA_FULL" -eq 1 ]; then
    SELECTED_CPP=("${ALL_CPP_TESTS[@]}")
    SELECTED_PY=("${ALL_PY_TESTS[@]}")
    return 0
  fi

  if [ "$AUTO_MODE" -eq 1 ] && [ "${#CHANGED_FILES[@]}" -gt 0 ] && { [ "$AREA_D3D12" -eq 1 ] || [ "$AREA_TESTS" -eq 1 ]; }; then
    local sel_out="$TMP_DIR/selected_tests.txt"
    python3 -I -B - "$ROOT" "${CHANGED_FILES[@]}" >"$sel_out" <<'PY'
import os, re, sys

root = sys.argv[1]
changed = set(sys.argv[2:])

cpp_roots = {
    "host_archive_draw": ["tests/host/archive_draw.cpp"],
    "host_cache_identity": ["tests/host/cache_identity.cpp", "src/util/sha1/sha1_util.cpp", "src/util/sha1/sha1.c"],
    "host_cache_prepare": ["tests/host/cache_prepare.c"],
    "host_compile_key": ["tests/host/compile_key.cpp", "tests/host/compile_key.py", "src/d3d12/d3d12_pipeline_graphics.cpp", "src/util/sha1/sha1_util.cpp", "src/util/sha1/sha1.c"],
    "host_compression": ["tests/host/compression.cpp"],
    "host_condition_variable": ["tests/host/condition_variable.cpp", "tests/host/condition_variable.py", "src/util/thread.hpp"],
    "host_denorm": ["tests/host/denorm.cpp"],
    "host_device_lines": ["tests/host/device_lines.cpp", "tests/swtor/fixtures/session.log"],
    "host_flight_cap": ["tests/host/flight_cap.cpp"],
    "host_format": ["tests/host/format.cpp"],
    "host_geometry_budget": ["tests/host/geometry_budget.cpp"],
    "host_gpu_error": ["tests/host/gpu_error.cpp", "tests/swtor/fixtures/session.log"],
    "host_hitch": ["tests/host/hitch.cpp", "tests/swtor/fixtures/session.log"],
    "host_late_fence": ["tests/host/late_fence.cpp"],
    "host_memory": ["tests/host/memory.cpp", "tests/swtor/fixtures/session.log"],
    "host_present_frames": ["tests/host/present_frames.cpp"],
    "host_present_pacing": ["tests/host/present_pacing.cpp"],
    "host_present_wait": ["tests/host/present_wait.cpp"],
    "host_ranges": ["tests/host/ranges.cpp"],
    "host_rc_self_move": ["tests/host/rc.cpp"],
    "host_reset_in_flight": ["tests/host/reset_in_flight.cpp"],
    "host_session": ["tests/host/session.cpp", "tests/swtor/fixtures/session.log"],
    "host_stats": ["tests/host/stats.cpp", "tests/swtor/fixtures/session.log"],
    "host_tessellation_fit": ["tests/host/tessellation_fit.cpp"],
    "host_window_lines": ["tests/host/window_lines.cpp", "tests/swtor/fixtures/session.log"],
}

py_roots = {
    "host_codegen_id": ["tests/host/codegen_id.py", "tools/codegen_id.py"],
    "host_diag_profile": ["tests/host/diag.py", "tools/mullion-diag"],
    "host_install": ["tests/host/install.py", "install.sh"],
    "host_lock": ["tests/host/lock.py", "tests/run.py"],
    "host_admission": ["tests/host/admission.py", "tests/run.py"],
    "host_frames": ["tests/host/frames.py", "tools/frames.py"],
}

shared_fallback = (
    "include/",
    "src/winemetal/winemetal.h",
    "tests/host/shim/",
    "tests/host/metal/",
    "tests/host/airconv_host.hpp",
    "tests/host/meson.build",
    "tests/reference/",
    "tests/swtor/fixtures/session.log",
)

for c in changed:
    if (
        any(c == p or (p.endswith("/") and c.startswith(p)) for p in shared_fallback)
        or (c.startswith("tests/") and "/" not in c[len("tests/"):] and c.endswith((".h", ".hpp")))
    ):
        print("FALLBACK_ALL")
        sys.exit(0)

inc_re = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)
search_dirs = ["src/util", "src/winemetal/unix", "tests/host/metal", "src", "include"]

def deps_of(start_files):
    seen = set()
    stack = list(start_files)
    while stack:
        rel = os.path.normpath(stack.pop()).replace(os.sep, "/")
        if rel in seen:
            continue
        seen.add(rel)
        full = os.path.join(root, rel)
        if not os.path.isfile(full):
            continue
        try:
            text = open(full, "r", errors="replace").read()
        except OSError:
            continue
        parent = os.path.dirname(rel)
        for inc in inc_re.findall(text):
            candidates = [os.path.normpath(os.path.join(parent, inc)).replace(os.sep, "/")]
            for d in search_dirs:
                candidates.append(os.path.normpath(os.path.join(d, inc)).replace(os.sep, "/"))
            for cand in candidates:
                if os.path.isfile(os.path.join(root, cand)):
                    if cand not in seen:
                        stack.append(cand)
                    break
    return seen

matched_cpp = [t for t, files in cpp_roots.items() if deps_of(files) & changed]
matched_py = [t for t, files in py_roots.items() if set(files) & changed]

unmatched_code = [
    c for c in changed
    if c.startswith(("src/d3d12/", "src/mullion/", "src/dxgi/", "src/winemetal/", "src/util/", "tests/"))
]
if not matched_cpp and not matched_py and unmatched_code:
    print("FALLBACK_ALL")
    sys.exit(0)

for t in matched_cpp:
    print("CPP " + t)
for t in matched_py:
    print("PY " + t)
PY
    local line fallback=0
    while IFS= read -r line; do
      case "$line" in
        FALLBACK_ALL) fallback=1 ;;
        CPP\ *) SELECTED_CPP+=("${line#CPP }") ;;
        PY\ *) SELECTED_PY+=("${line#PY }") ;;
      esac
    done <"$sel_out"
    if [ "$fallback" -eq 1 ]; then
      SELECTED_CPP=("${ALL_CPP_TESTS[@]}")
      SELECTED_PY=("${ALL_PY_TESTS[@]}")
    fi
  else
    if [ "$AREA_D3D12" -eq 1 ]; then
      SELECTED_CPP=("${ALL_CPP_TESTS[@]}")
    fi
    if [ "$AREA_TESTS" -eq 1 ]; then
      SELECTED_CPP=("${ALL_CPP_TESTS[@]}")
      SELECTED_PY=("${ALL_PY_TESTS[@]}")
    fi
  fi

  if [ "$AREA_AIRCONV" -eq 1 ]; then
    local found=0 t
    for t in ${SELECTED_CPP[@]+"${SELECTED_CPP[@]}"}; do
      if [ "$t" = "host_denorm" ]; then
        found=1
      fi
    done
    if [ "$found" -eq 0 ]; then
      SELECTED_CPP+=("host_denorm")
    fi
    found=0
    for t in ${SELECTED_PY[@]+"${SELECTED_PY[@]}"}; do
      if [ "$t" = "host_codegen_id" ]; then
        found=1
      fi
    done
    if [ "$found" -eq 0 ]; then
      SELECTED_PY+=("host_codegen_id")
    fi
  fi
}

if [ -n "$TESTS" ]; then
  select_named_tests
else
  select_tests
fi

active_areas() {
  local out=""
  if [ "$AREA_DOCS" -eq 1 ]; then out="${out:+$out,}docs"; fi
  if [ "$AREA_CI" -eq 1 ]; then out="${out:+$out,}ci"; fi
  if [ "$AREA_AIRCONV" -eq 1 ]; then out="${out:+$out,}airconv"; fi
  if [ "$AREA_D3D12" -eq 1 ]; then out="${out:+$out,}d3d12"; fi
  if [ "$AREA_TESTS" -eq 1 ]; then out="${out:+$out,}tests"; fi
  if [ "$AREA_FULL" -eq 1 ]; then out="full"; fi
  printf '%s\n' "${out:-none}"
}

printf 'verify.sh: areas=%s jobs=%s\n' "$(active_areas)" "$JOBS"
if [ "$AUTO_MODE" -eq 1 ]; then
  if [ "${#CHANGED_FILES[@]}" -eq 0 ]; then
    printf 'verify.sh: changed files (0): none\n'
  else
    printf 'verify.sh: changed files (%s): %s\n' "${#CHANGED_FILES[@]}" "${CHANGED_FILES[*]}"
  fi
fi

if [ "$AREA_AIRCONV" -eq 1 ]; then
  printf 'WARNING: src/airconv/ is a High path (shader codegen id; any byte change invalidates players'\'' shader caches — see AGENTS.md and docs/swtor/caches.md).\n'
fi

if [ "$NEEDS_MAC_RUN" -eq 1 ] && [ "$(uname -s)" != "Darwin" ]; then
  printf 'Needs the Mac run: GPU/Metal/Windows D3D12 or Apple LLVM converter paths cannot be executed on %s.\n' "$(uname -s)"
fi

if [ "$DRY_RUN" -eq 1 ]; then
  if [ "$AREA_DOCS" -eq 1 ] && [ "$AREA_CI" -eq 0 ] && [ "$AREA_AIRCONV" -eq 0 ] && [ "$AREA_D3D12" -eq 0 ] && [ "$AREA_TESTS" -eq 0 ]; then
    printf 'dry-run: docs-only check (skips all builds and tests)\n'
  fi
  if [ "$AREA_CI" -eq 1 ]; then
    printf 'dry-run: ci checks: actionlint, zsh -n .github/swtor/*.zsh, bash -n tools/*.sh, shellcheck -S warning tools/*.sh, py_compile, breaks_test.py, bash 3.2 build-macos check\n'
  fi
  if [ "${#SELECTED_PY[@]}" -gt 0 ]; then
    printf 'dry-run: python host tests (%s): %s\n' "${#SELECTED_PY[@]}" "${SELECTED_PY[*]}"
  fi
  if [ "${#SELECTED_CPP[@]}" -gt 0 ]; then
    printf 'dry-run: c/c++ host tests (%s): %s\n' "${#SELECTED_CPP[@]}" "${SELECTED_CPP[*]}"
  fi
  if [ -n "$MESON_DIR" ]; then
    printf 'dry-run: meson host tests in %s\n' "$MESON_DIR"
  fi
  exit 0
fi

run_docs_check() {
  local f bad=0
  for f in ${CHANGED_FILES[@]+"${CHANGED_FILES[@]}"}; do
    case "$f" in
      *.md|docs/*)
        [ -f "$f" ] || continue
        if grep -nE '^(<<<<<<<|=======|>>>>>>>)' "$f" >/dev/null 2>&1; then
          printf 'FAIL docs conflict marker in %s\n' "$f" >&2
          bad=1
        fi
        ;;
    esac
  done
  [ "$bad" -eq 0 ] || exit 1
  printf 'PASS docs-only check (skipped builds and tests)\n'
}

run_ci_checks() {
  if actionlint --version >/dev/null 2>&1 && { ! command -v shellcheck >/dev/null 2>&1 || shellcheck --version >/dev/null 2>&1; }; then
    actionlint .github/workflows/swtor.yml
    printf 'PASS actionlint .github/workflows/swtor.yml\n'
  elif command -v mise >/dev/null 2>&1; then
    mise x actionlint@1.7.12 shellcheck@0.11.0 -- actionlint .github/workflows/swtor.yml
    printf 'PASS actionlint .github/workflows/swtor.yml\n'
  else
    printf 'SKIP actionlint (not installed)\n'
  fi

  if command -v zsh >/dev/null 2>&1; then
    local f
    for f in .github/swtor/*.zsh; do
      [ -e "$f" ] || continue
      zsh -n "$f"
    done
    printf 'PASS zsh -n .github/swtor/*.zsh\n'
  else
    printf 'SKIP zsh -n (zsh not installed)\n'
  fi

  local shf
  local sh_files=()
  for shf in tools/*.sh; do
    [ -e "$shf" ] || continue
    bash -n "$shf"
    sh_files+=("$shf")
  done
  if [ "${#sh_files[@]}" -gt 0 ]; then
    printf 'PASS bash -n %s\n' "${sh_files[*]}"
    if shellcheck --version >/dev/null 2>&1; then
      shellcheck -S warning "${sh_files[@]}"
      printf 'PASS shellcheck -S warning %s\n' "${sh_files[*]}"
    elif command -v mise >/dev/null 2>&1; then
      mise x shellcheck@0.11.0 -- shellcheck -S warning "${sh_files[@]}"
      printf 'PASS shellcheck -S warning %s\n' "${sh_files[*]}"
    else
      printf 'SKIP shellcheck (not installed)\n'
    fi
  fi

  local py_files=(.github/swtor/check-build.py .github/swtor/breaks.py .github/swtor/breaks_test.py)
  local pyf
  for pyf in tools/*.py; do
    if [ -e "$pyf" ]; then
      py_files+=("$pyf")
    fi
  done
  python3 -I - "$TMP_DIR/pycache" "${py_files[@]}" <<'PY'
import os, py_compile, sys

out_dir = sys.argv[1]
os.makedirs(out_dir, exist_ok=True)
for idx, path in enumerate(sys.argv[2:]):
    py_compile.compile(path, cfile=os.path.join(out_dir, f"{idx}.pyc"), doraise=True)
PY
  printf 'PASS py_compile %s\n' "${py_files[*]}"

  python3 -I -B .github/swtor/breaks_test.py >"$TMP_DIR/breaks_test.log" 2>&1 ||
    { cat "$TMP_DIR/breaks_test.log" >&2; exit 1; }
  printf 'PASS .github/swtor/breaks_test.py\n'

  awk '/^  build-macos:$/ { on = 1; seen = 1; next } /^  [a-z0-9_-]+:$/ { on = 0 }
    on && /^[[:space:]]*(run:[[:space:]]*)?(\[\[|\(\()/ && !/(\]\]|\)\))[[:space:]]*\|\|/ {
      printf "FAIL %s:%d: bare [[ ]] or (( )) in build-macos without ||\n", FILENAME, FNR > "/dev/stderr"
      bad = 1
    }
    END {
      if (!seen) {
        print "FAIL .github/workflows/swtor.yml: build-macos job not found" > "/dev/stderr"
        exit 1
      }
      exit bad
    }' .github/workflows/swtor.yml
  printf 'PASS bash 3.2 build-macos check\n'
}

CCACHE_ACTIVE=0
setup_ccache() {
  if [ -n "${CCACHE_DISABLE+x}" ] || [ "${MULLION_NO_CCACHE:-0}" = "1" ]; then
    return 0
  fi
  if [ -x ".github/swtor/ccache.zsh" ] && command -v zsh >/dev/null 2>&1 && command -v ccache >/dev/null 2>&1; then
    local exports
    exports=$(.github/swtor/ccache.zsh local)
    if [ -n "$exports" ]; then
      eval "$exports"
      export CCACHE_STATSLOG="$TMP_DIR/ccache-stats.log"
      CCACHE_ACTIVE=1
    fi
  fi
}

sha256_file() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | cut -d' ' -f1
  else
    sha256sum "$1" | cut -d' ' -f1
  fi
}

stage_generated_inc() {
  local name=$1 src_file=$2
  local hash dir dest tmp_dest
  hash=$(sha256_file "$src_file" | cut -c1-16)
  if [ -n "${MULLION_CACHE_DIR:-}" ]; then
    dir="$MULLION_CACHE_DIR/verify-gen/$hash"
  else
    dir="${XDG_CACHE_HOME:-$HOME/.cache}/mullion/verify-gen/$hash"
  fi
  if mkdir -p "$dir" 2>/dev/null; then
    dest="$dir/$name"
    if [ ! -f "$dest" ]; then
      tmp_dest="$dir/.${name}.tmp.$$"
      cp "$src_file" "$tmp_dest"
      mv -f "$tmp_dest" "$dest"
    fi
    printf '%s\n' "$dir"
  else
    mkdir -p "$TMP_DIR/gen/$hash"
    cp "$src_file" "$TMP_DIR/gen/$hash/$name"
    printf '%s\n' "$TMP_DIR/gen/$hash"
  fi
}

has_sqlite3_header() {
  printf '#include <sqlite3.h>\nint main(void) { return 0; }\n' | cc -x c - -fsyntax-only >/dev/null 2>&1
}

GEN_COMPILE_KEY_DIR=""
GEN_CONDVAR_DIR=""

prepare_generated_headers() {
  local t
  for t in "${SELECTED_CPP[@]}"; do
    case "$t" in
      host_compile_key)
        python3 -I -B tests/host/compile_key.py src/d3d12/d3d12_pipeline_graphics.cpp "$TMP_DIR/compile_key_arguments.inc"
        GEN_COMPILE_KEY_DIR=$(stage_generated_inc compile_key_arguments.inc "$TMP_DIR/compile_key_arguments.inc")
        ;;
      host_condition_variable)
        python3 -I -B tests/host/condition_variable.py src/util/thread.hpp "$TMP_DIR/condition_variable.inc"
        GEN_CONDVAR_DIR=$(stage_generated_inc condition_variable.inc "$TMP_DIR/condition_variable.inc")
        ;;
    esac
  done
}

build_one_cpp_test() {
  local name=$1
  local obj_dir="$TMP_DIR/obj/$name"
  local bin="$TMP_DIR/bin/$name"
  local log="$TMP_DIR/logs/$name.build.log"
  mkdir -p "$obj_dir" "$TMP_DIR/bin" "$TMP_DIR/logs"

  # GCC has no __cdecl on Linux, which src/util/log/log.hpp uses; clang does
  local cxx="${CXX:-}"
  if [ -z "$cxx" ]; then
    cxx=c++
    if command -v clang++ >/dev/null 2>&1; then
      cxx=clang++
    fi
  fi
  local cc_bin="${CC:-cc}"
  local srcs=() cflags=() cxxflags=() ldflags=()

  case "$name" in
    host_archive_draw)
      srcs=(tests/host/archive_draw.cpp); ldflags=(-pthread) ;;
    host_cache_identity)
      srcs=(tests/host/cache_identity.cpp src/util/sha1/sha1_util.cpp src/util/sha1/sha1.c)
      cflags=(-Isrc/util); cxxflags=(-Isrc/util) ;;
    host_cache_prepare)
      srcs=(tests/host/cache_prepare.c); ldflags=(-lsqlite3) ;;
    host_compile_key)
      srcs=(tests/host/compile_key.cpp src/util/sha1/sha1_util.cpp src/util/sha1/sha1.c)
      cflags=(-Isrc/util); cxxflags=(-Isrc/util "-I$GEN_COMPILE_KEY_DIR") ;;
    host_compression)
      srcs=(tests/host/compression.cpp) ;;
    host_condition_variable)
      srcs=(tests/host/condition_variable.cpp)
      cxxflags=("-I$GEN_CONDVAR_DIR"); ldflags=(-pthread) ;;
    host_denorm)
      srcs=(tests/host/denorm.cpp); cxxflags=(-Itests/host/metal) ;;
    host_device_lines)
      srcs=(tests/host/device_lines.cpp) ;;
    host_flight_cap)
      srcs=(tests/host/flight_cap.cpp); cxxflags=(-Isrc/winemetal/unix) ;;
    host_format)
      srcs=(tests/host/format.cpp); cxxflags=(-Iinclude/native/windows -Iinclude/native/directx) ;;
    host_geometry_budget)
      srcs=(tests/host/geometry_budget.cpp); cxxflags=(-Iinclude/native/windows -Iinclude/native/directx) ;;
    host_gpu_error)
      srcs=(tests/host/gpu_error.cpp) ;;
    host_hitch)
      srcs=(tests/host/hitch.cpp); ldflags=(-pthread) ;;
    host_late_fence)
      srcs=(tests/host/late_fence.cpp) ;;
    host_memory)
      srcs=(tests/host/memory.cpp) ;;
    host_present_frames)
      srcs=(tests/host/present_frames.cpp); ldflags=(-pthread) ;;
    host_present_pacing)
      srcs=(tests/host/present_pacing.cpp) ;;
    host_present_wait)
      srcs=(tests/host/present_wait.cpp) ;;
    host_ranges)
      srcs=(tests/host/ranges.cpp) ;;
    host_rc_self_move)
      srcs=(tests/host/rc.cpp) ;;
    host_reset_in_flight)
      srcs=(tests/host/reset_in_flight.cpp) ;;
    host_session)
      srcs=(tests/host/session.cpp) ;;
    host_stats)
      srcs=(tests/host/stats.cpp) ;;
    host_tessellation_fit)
      srcs=(tests/host/tessellation_fit.cpp) ;;
    host_window_lines)
      srcs=(tests/host/window_lines.cpp) ;;
    *)
      printf 'verify.sh: unknown C/C++ test %s\n' "$name" >&2
      return 1
      ;;
  esac

  local objs=() idx=0 s obj
  for s in "${srcs[@]}"; do
    obj="$obj_dir/$idx.o"
    objs+=("$obj")
    idx=$((idx + 1))
    case "$s" in
      *.c)
        "$cc_bin" -O2 -c "$s" -o "$obj" ${cflags[@]+"${cflags[@]}"} >>"$log" 2>&1 || return 1
        ;;
      *)
        "$cxx" -std=c++20 -O2 -c "$s" -o "$obj" ${cxxflags[@]+"${cxxflags[@]}"} >>"$log" 2>&1 || return 1
        ;;
    esac
  done

  if [ "$name" = "host_cache_prepare" ]; then
    "$cc_bin" "${objs[@]}" -o "$bin" ${ldflags[@]+"${ldflags[@]}"} >>"$log" 2>&1 || return 1
  else
    "$cxx" "${objs[@]}" -o "$bin" ${ldflags[@]+"${ldflags[@]}"} >>"$log" 2>&1 || return 1
  fi
}

run_one_cpp_test() {
  local name=$1
  local bin="$TMP_DIR/bin/$name"
  local log="$TMP_DIR/logs/$name.run.log"
  local args=()
  case "$name" in
    host_device_lines|host_gpu_error|host_hitch|host_memory|host_session|host_stats|host_window_lines)
      args=(tests/swtor/fixtures/session.log)
      ;;
  esac
  "$bin" ${args[@]+"${args[@]}"} >"$log" 2>&1
}

run_cpp_tests() {
  [ "${#SELECTED_CPP[@]}" -gt 0 ] || return 0
  setup_ccache
  prepare_generated_headers

  local runnable=() skipped=() t
  local has_sqlite=0
  local has_dx_sub=0
  if [ -f include/native/directx/d3d12.h ]; then
    has_dx_sub=1
  fi
  if has_sqlite3_header; then
    has_sqlite=1
  fi

  for t in "${SELECTED_CPP[@]}"; do
    case "$t" in
      host_cache_prepare)
        if [ "$has_sqlite" -eq 0 ]; then
          skipped+=("$t (sqlite3.h not installed)")
          continue
        fi
        ;;
      host_format|host_geometry_budget)
        if [ "$has_dx_sub" -eq 0 ]; then
          skipped+=("$t (submodule include/native/directx not initialized; run .github/swtor/toolchain.zsh submodules)")
          continue
        fi
        ;;
    esac
    runnable+=("$t")
  done

  local pids=() names=() build_fail=0
  for t in ${runnable[@]+"${runnable[@]}"}; do
    build_one_cpp_test "$t" &
    pids+=("$!")
    names+=("$t")
    if [ "${#pids[@]}" -ge "$JOBS" ]; then
      if ! wait "${pids[0]}"; then
        printf 'FAIL build %s\n' "${names[0]}" >&2
        cat "$TMP_DIR/logs/${names[0]}.build.log" >&2 || true
        build_fail=1
      fi
      pids=("${pids[@]:1}")
      names=("${names[@]:1}")
    fi
  done

  local i=0
  while [ "$i" -lt "${#pids[@]}" ]; do
    if ! wait "${pids[$i]}"; then
      printf 'FAIL build %s\n' "${names[$i]}" >&2
      cat "$TMP_DIR/logs/${names[$i]}.build.log" >&2 || true
      build_fail=1
    fi
    i=$((i + 1))
  done

  if [ "$CCACHE_ACTIVE" -eq 1 ] && [ -s "$CCACHE_STATSLOG" ]; then
    local stats_out
    stats_out=$(CCACHE_STATSLOG="$CCACHE_STATSLOG" ccache --show-log-stats 2>/dev/null || true)
    if [ -n "$stats_out" ]; then
      printf 'ccache:\n%s\n' "$stats_out"
    fi
  fi

  [ "$build_fail" -eq 0 ] || exit 1

  local passed=0 failed=0
  for t in ${runnable[@]+"${runnable[@]}"}; do
    if run_one_cpp_test "$t"; then
      passed=$((passed + 1))
    else
      printf 'FAIL %s\n' "$t" >&2
      cat "$TMP_DIR/logs/$t.run.log" >&2 || true
      failed=$((failed + 1))
    fi
  done

  for t in ${skipped[@]+"${skipped[@]}"}; do
    printf 'SKIP %s\n' "$t"
  done
  printf 'PASS host C/C++ tests: %s passed, %s failed, %s skipped\n' "$passed" "$failed" "${#skipped[@]}"
  [ "$failed" -eq 0 ] || exit 1
  if [ -n "$TESTS" ] && [ "${#skipped[@]}" -gt 0 ]; then
    printf 'FAIL --tests: a named test was skipped\n' >&2
    exit 1
  fi
}

run_one_py_test() {
  local t=$1 log=$2
  case "$t" in
    host_codegen_id)
      PYTHONDONTWRITEBYTECODE=1 python3 -B tests/host/codegen_id.py tools/codegen_id.py >"$log" 2>&1 ;;
    host_diag_profile)
      PYTHONDONTWRITEBYTECODE=1 python3 -B tests/host/diag.py >"$log" 2>&1 ;;
    host_install)
      PYTHONDONTWRITEBYTECODE=1 python3 -B tests/host/install.py install.sh >"$log" 2>&1 ;;
    host_lock)
      PYTHONDONTWRITEBYTECODE=1 python3 -B tests/host/lock.py tests/run.py >"$log" 2>&1 ;;
    host_admission)
      PYTHONDONTWRITEBYTECODE=1 python3 -B tests/host/admission.py tests/run.py >"$log" 2>&1 ;;
    host_frames)
      PYTHONDONTWRITEBYTECODE=1 python3 -B tests/host/frames.py tools/frames.py >"$log" 2>&1 ;;
    *)
      printf 'verify.sh: unknown Python test %s\n' "$t" >&2
      return 1 ;;
  esac
}

run_py_tests() {
  [ "${#SELECTED_PY[@]}" -gt 0 ] || return 0
  local t passed=0 failed=0
  local pids=() names=()
  mkdir -p "$TMP_DIR/logs"
  for t in "${SELECTED_PY[@]}"; do
    run_one_py_test "$t" "$TMP_DIR/logs/$t.log" &
    pids+=("$!")
    names+=("$t")
    if [ "${#pids[@]}" -ge "$JOBS" ]; then
      if wait "${pids[0]}"; then
        passed=$((passed + 1))
      else
        printf 'FAIL %s\n' "${names[0]}" >&2
        cat "$TMP_DIR/logs/${names[0]}.log" >&2 || true
        failed=$((failed + 1))
      fi
      pids=("${pids[@]:1}")
      names=("${names[@]:1}")
    fi
  done
  local i=0
  while [ "$i" -lt "${#pids[@]}" ]; do
    if wait "${pids[$i]}"; then
      passed=$((passed + 1))
    else
      printf 'FAIL %s\n' "${names[$i]}" >&2
      cat "$TMP_DIR/logs/${names[$i]}.log" >&2 || true
      failed=$((failed + 1))
    fi
    i=$((i + 1))
  done
  printf 'PASS host Python tests: %s passed, %s failed\n' "$passed" "$failed"
  [ "$failed" -eq 0 ] || exit 1
}

run_meson_tests() {
  [ -n "$MESON_DIR" ] || return 0
  if ! command -v meson >/dev/null 2>&1; then
    printf 'verify.sh: --meson %s requested, but meson is not installed\n' "$MESON_DIR" >&2
    exit 1
  fi
  if [ "$AREA_AIRCONV" -eq 1 ] && [ "$AREA_FULL" -eq 0 ] && [ "$AREA_D3D12" -eq 0 ] && [ "$AREA_TESTS" -eq 0 ]; then
    meson test -C "$MESON_DIR" host_guard_static_ranges host_check_root_ranges host_converter_fixes \
      host_readerio_frame host_ray_dispatchers host_parse_shared host_coherent_version host_texel_forms --print-errorlogs
  else
    meson test -C "$MESON_DIR" 'host_*' --exclude host_mutate --print-errorlogs
  fi
}

if [ "$AREA_DOCS" -eq 1 ] && [ "$AREA_CI" -eq 0 ] && [ "$AREA_AIRCONV" -eq 0 ] && [ "$AREA_D3D12" -eq 0 ] && [ "$AREA_TESTS" -eq 0 ]; then
  run_docs_check
  exit 0
fi

if [ "$AREA_CI" -eq 1 ]; then
  run_ci_checks
fi
run_py_tests
run_cpp_tests
run_meson_tests
