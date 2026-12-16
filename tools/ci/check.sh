#!/bin/sh
# The repository's checks, in one place for the local git hooks (tools/git-hooks) and for CI (.github/workflows).
#
#   check.sh hygiene --staged | <range>   no binaries, no personal data, ASCII only, Markdown that renders as written
#   check.sh messages <range>             every commit message against tools/git-hooks/commit-msg
#   check.sh compile                      syntax check of the glibc C and C++ (an arm64 Linux host, as SteamOS)
#   check.sh bionic                       syntax check of the Android base programs against the NDK (NDK=<ndk>)
#   check.sh shell [<range>]              bash -n, sh -n and shellcheck -S error, on every script or on the changed ones
#   check.sh changed <range>              which of code, shell and android the range touches (for CI)
#
# A range is <base>..<head>; a base of all zeros (a new branch) means the commits not yet on origin/main.
# Headers that compile needs are fetched once into .ci-cache (OpenVR and OpenXR, the versions the builds use).
# POSIX sh, so that it also runs under macOS's /bin/sh in the pre-commit hook.
set -u
ROOT=$(git rev-parse --show-toplevel) || exit 1
cd "$ROOT" || exit 1
fail=0
err() { echo "check: $*" >&2; fail=1; }

OPENVR_TAG=v2.15.6              # steamvr/driver_q3s/build.sh
OPENXR_TAG=release-1.1.43       # tools/xrcheck/run.sh
CACHE="$ROOT/.ci-cache"

# range <a..b>: sets BASE and HEAD, with a new branch's zero base replaced by its fork point from origin/main.
range() {
  BASE=${1%%..*}; HEAD=${1##*..}
  if [ -z "$BASE" ] || echo "$BASE" | grep -Eq '^0+$' || ! git cat-file -e "$BASE^{commit}" 2>/dev/null; then
    BASE=$(git merge-base origin/main "$HEAD" 2>/dev/null || git hash-object -t tree /dev/null)
  fi
}

# Added lines as "<file>: <line>", from the index (--staged) or from a range.
added() {
  if [ "$1" = --staged ]; then git diff --cached -U0 --diff-filter=AM; else range "$1"; git diff -U0 --diff-filter=AM "$BASE" "$HEAD"; fi |
    awk '/^\+\+\+ b\// { f = substr($0, 7); next } /^\+/ && !/^\+\+\+/ { print f ": " substr($0, 2) }'
}
changed_files() {
  if [ "$1" = --staged ]; then git diff --cached --name-only --diff-filter=AM; else range "$1"; git diff --name-only --diff-filter=AM "$BASE" "$HEAD"; fi
}

hygiene() {
  if [ "$1" = --staged ]; then bin=$(git diff --cached --numstat --diff-filter=AM | awk '$1 == "-" { print $3 }')
  else range "$1"; bin=$(git diff --numstat --diff-filter=AM "$BASE" "$HEAD" | awk '$1 == "-" { print $3 }'); fi
  [ -z "$bin" ] || err "binary files: $bin"
  lines=$(added "$1")
  hit=$(printf '%s\n' "$lines" | grep -E '([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}' | head -3)
  [ -z "$hit" ] || err "MAC address in added lines (write a time range as HH:MM:SS to HH:MM:SS): $(printf '%s' "$hit" | cut -c1-100)"
  hit=$(printf '%s\n' "$lines" | grep -E '7656119[0-9]{10}' | head -3)
  [ -z "$hit" ] || err "Steam ID in added lines: $(printf '%s' "$hit" | cut -c1-100)"
  words="$(git rev-parse --git-dir)/info/q3s-private-words"   # network names and the like, kept out of the repository
  if [ -s "$words" ]; then
    hit=$(printf '%s\n' "$lines" | grep -i -F -f "$words" | cut -d: -f1 | sort -u)
    [ -z "$hit" ] || err "a word from .git/info/q3s-private-words in: $hit"
  fi
  hit=$(printf '%s\n' "$lines" | grep -v -E '^(mesa/patches|kernel/[^:]*patch)' | LC_ALL=C grep '[^ -~	]' | cut -c1-100 | head -3)
  [ -z "$hit" ] || err "non-ASCII characters in added lines: $hit"
  # Markdown outside code spans: a raw <word> is an HTML tag (hidden when rendered), a lone ~ pairs into struck text.
  md=$(printf '%s\n' "$lines" | grep -E '^[^:]*\.md: ' | grep -v -E '^[^:]*\.md: (    |```)' | sed -E 's/`[^`]*`//g')
  hit=$(printf '%s\n' "$md" | grep -E ': .*<[A-Za-z/][^> ]{0,24}>' | cut -c1-100 | head -3)
  [ -z "$hit" ] || err "raw <placeholder> in Markdown (put it in backticks): $hit"
  hit=$(printf '%s\n' "$md" | grep -E ': .*~' | cut -c1-100 | head -3)
  [ -z "$hit" ] || err "~ in Markdown text (write about, or use backticks for paths): $hit"
}

messages() {
  range "$1"
  n=0
  for c in $(git rev-list --no-merges "$BASE..$HEAD"); do
    git log -1 --format=%B "$c" > "$CACHE.msg"
    out=$(sh tools/git-hooks/commit-msg "$CACHE.msg" 2>&1) || { fail=1; printf '%s\n' "$out" | sed "s/^/$(git log -1 --format=%h "$c"): /" >&2; }
    n=$((n + 1))
  done
  rm -f "$CACHE.msg"
  echo "check: $n commit messages"
}

headers() {
  mkdir -p "$CACHE/openvr" "$CACHE/openxr/openxr"
  for h in openvr_driver.h openvr.h; do
    [ -s "$CACHE/openvr/$h" ] || curl -fsSL -o "$CACHE/openvr/$h" \
      "https://raw.githubusercontent.com/ValveSoftware/openvr/$OPENVR_TAG/headers/$h" || err "cannot fetch $h"
  done
  for h in openxr.h openxr_platform_defines.h openxr_loader_negotiation.h; do
    [ -s "$CACHE/openxr/openxr/$h" ] || curl -fsSL -o "$CACHE/openxr/openxr/$h" \
      "https://raw.githubusercontent.com/KhronosGroup/OpenXR-SDK/$OPENXR_TAG/include/openxr/$h" || err "cannot fetch $h"
  done
}

# The Android base programs that run on Android's libc (androidbase/build.sh), and the lens oracle that runs there too.
BIONIC="androidbase/q3s-supervisor.c androidbase/q3s-standins.c androidbase/q3s-vrdevice.c androidbase/q3s-trackbridge.c
androidbase/q3s-audiobridge.c androidbase/q3s-micbridge.c androidbase/q3s-cambridge.c androidbase/q3s-sensorlockstate.c
tools/lenscheck/meshoracle.c"

compile() {
  [ "$(uname -m)" = aarch64 ] || { err "compile needs an arm64 Linux host (SteamOS's ABI)"; return; }
  headers
  n=0
  for f in $(git ls-files '*.c'); do
    case " $(echo $BIONIC) " in *" $f "*) continue;; esac
    extra=
    case $f in
      tools/audio/*) extra=$(pkg-config --cflags libpipewire-0.3) ;;
      tools/xrcheck/*) extra="-I $CACHE/openxr" ;;
    esac
    # shellcheck disable=SC2086
    gcc -fsyntax-only -std=gnu11 -Wall -Wextra -Werror -I include $extra "$f" || err "compile: $f"
    n=$((n + 1))
  done
  for f in $(git ls-files '*.cpp'); do
    g++ -fsyntax-only -std=c++17 -Wall -Wextra -Werror -isystem "$CACHE/openvr" -I include \
      -I steamvr/driver_q3s/src -I steamvr/driver_q3s/tools "$f" || err "compile: $f"
    n=$((n + 1))
  done
  echo "check: compiled $n files"
}

bionic() {
  NDK=${NDK:-${ANDROID_NDK_LATEST_HOME:-}}
  T="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
  [ -d "$T/sysroot" ] || { err "bionic needs NDK=<android-ndk>"; return; }
  # The NDK's own clang where it can run (x86-64), else the host's clang on the NDK's sysroot, as androidbase/build.sh.
  if [ -x "$T/bin/clang" ] && "$T/bin/clang" --version >/dev/null 2>&1; then CLANG="$T/bin/clang"
  elif command -v clang >/dev/null; then CLANG=clang
  else err "bionic needs clang (the NDK's or the host's)"; return; fi
  for f in $BIONIC; do
    "$CLANG" --target=aarch64-linux-android31 --sysroot="$T/sysroot" -fsyntax-only -Wall -Wextra -Werror -I include "$f" ||
      err "bionic: $f"
  done
  echo "check: compiled $(echo $BIONIC | wc -w | tr -d ' ') files against bionic ($(basename "$NDK"), $CLANG)"
}

scripts() { git ls-files '*.sh' initramfs/init tools/git-hooks tools/ci | sort -u; }
shell() {
  if [ $# -gt 0 ]; then list=$(changed_files "$1" | grep -x -F -f "$CACHE.scripts" 2>/dev/null)
  else list=$(scripts); fi
  for f in $list; do
    case $f in initramfs/init|tools/git-hooks/*|tools/ci/*) sh -n "$f" || err "sh -n: $f";; *) bash -n "$f" || err "bash -n: $f";; esac
    shellcheck -S error "$f" || err "shellcheck: $f"
  done
  echo "check: $(echo $list | wc -w | tr -d ' ') scripts"
}

case ${1:-} in
  hygiene) hygiene "${2:?range or --staged}" ;;
  messages) mkdir -p "$CACHE"; messages "${2:?range}" ;;
  compile) compile ;;
  bionic) bionic ;;
  shell) mkdir -p "$CACHE"; scripts > "$CACHE.scripts"; if [ $# -gt 1 ]; then shell "$2"; else shell; fi; rm -f "$CACHE.scripts" ;;
  changed)
    files=$(changed_files "${2:?range}")
    printf '%s\n' "$files" | grep -Eq '\.(c|cpp|h)$' && echo code=true || echo code=false
    mkdir -p "$CACHE"; scripts > "$CACHE.scripts"
    printf '%s\n' "$files" | grep -q -x -F -f "$CACHE.scripts" && echo shell=true || echo shell=false
    rm -f "$CACHE.scripts"
    printf '%s\n' "$files" | grep -Eq '^(androidbase/|include/|tools/lenscheck/meshoracle\.c)' && echo android=true || echo android=false ;;
  *) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
exit $fail
