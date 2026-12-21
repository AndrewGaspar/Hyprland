#!/usr/bin/env bash
# Tests the fishfood-session-inner launcher that `scripts/fishfood.sh gen-session` writes, without
# starting a compositor or uwsm. It generates the launcher into a scratch XDG_DATA_HOME for a
# scratch fishfood worktree (whose path has a space and a quote in it, to exercise the quoting),
# copies it with ONLY the two system paths it execs (/usr/bin/start-hyprland and the packaged
# session-inner) pointed at stubs that print their argv and environment, swaps stub compositor
# binaries in, and checks which exit path each case takes and with what environment.
#
#   scripts/fishfood-session-inner-test.sh     (exit status 0 = all cases passed)
#
# The `hang` cases take ~10s and ~12s: they wait out the real --version timeout.
# FISHFOOD_TEST_REAL_BIN=<build>/Hyprland adds a case that runs the good path against a real build.

set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(mktemp -d "${TMPDIR:-/tmp}/fishfood-inner-test.XXXXXX")
trap 'rm -rf -- "$ROOT"' EXIT
T="$ROOT/fish food's"
FAILS=0

mkdir -p "$T/wt/build/bin" "$T/stub" "$T/fakebin" "$T/home" "$T/conf" "$T/data" "$T/va"
echo '-- test config' >"$T/conf/xr.lua"
: >"$T/va/hypxr_drv_video.so"

XDG_DATA_HOME="$T/data" HYPXRLAND_FISHFOOD="$T/wt" HYPXRLAND_FISHFOOD_CONF="$T/conf/xr.lua" \
    bash "$HERE/fishfood.sh" gen-session >/dev/null
GEN="$T/data/hypxrland/fishfood-session-inner"
INNER="$T/inner"

pass() { echo "  ok   $*"; }
fail() {
    echo "  FAIL $*"
    FAILS=$((FAILS + 1))
}
check() { # check <description> <command...>
    local what=$1
    shift
    if "$@"; then pass "$what"; else fail "$what"; fi
}
has_line() { grep -qxF -- "$2" <<<"$1"; }

echo "== generated file"
check "is mode 755" test "$(stat -c %a "$GEN")" = 755
check "passes sh -n" sh -n "$GEN"
check "never runs uwsm" bash -c '! grep -v "^ *#" "$1" | grep -q uwsm\ start' _ "$GEN"
if command -v shellcheck >/dev/null; then
    check "passes shellcheck" shellcheck -s sh "$GEN"
else
    echo "  skip shellcheck (not installed)"
fi

# The copy differs from the generated file in exactly the two exec targets.
sed -e "s|^ff_start=.*|ff_start='$ROOT/fish food'\\\\''s/stub/start-hyprland'|" \
    -e "s|^ff_packaged_inner=.*|ff_packaged_inner='$ROOT/fish food'\\\\''s/stub/session-inner'|" \
    "$GEN" >"$INNER"
chmod 755 "$INNER"
check "test copy changes only the two exec targets" \
    test "$(diff "$GEN" "$INNER" | grep -c '^>')" = 2

cat >"$T/stub/start-hyprland" <<'EOF'
#!/bin/sh
echo "EXEC ${0##*/} argc=$#"
for a; do echo "ARG [$a]"; done
for v in HYPXRLAND_SESSION LIBVA_DRIVER_NAME LIBVA_DRIVERS_PATH UWSM_FINALIZE_VARNAMES PATH; do
    echo "ENV $v=$(printenv "$v" || echo '<unset>')"
done
EOF
chmod 755 "$T/stub/start-hyprland"
PACKAGED_STUB=$(cat "$T/stub/start-hyprland")

# notify-send logs instead of notifying; sleep returns at once so the notify loop runs now.
printf '#!/bin/sh\nprintf "%%s\\n" "$*" >>"$NOTIFY_LOG"\n' >"$T/fakebin/notify-send"
printf '#!/bin/sh\nexit 0\n' >"$T/fakebin/sleep"
chmod 755 "$T/fakebin/notify-send" "$T/fakebin/sleep"

GOOD_STUB='#!/bin/sh
[ "$1" = --version ] && echo "Hyprland stub"
exit 0'
BASE_PATH="$T/fakebin:/usr/bin:/bin"

set_bin() { # set_bin <script text> | set_bin --missing | set_bin --file|--link <path>
    rm -f -- "$T/wt/build/Hyprland"
    case $1 in
        --missing) ;;
        --link) ln -s -- "$2" "$T/wt/build/Hyprland" ;;
        --file) cp -- "$2" "$T/wt/build/Hyprland" && chmod 755 "$T/wt/build/Hyprland" ;;
        *) printf '%s\n' "$1" >"$T/wt/build/Hyprland" && chmod 755 "$T/wt/build/Hyprland" ;;
    esac
}
set_packaged() { # set_packaged on|off
    rm -f -- "$T/stub/session-inner"
    if [[ $1 == on ]]; then
        printf '%s\n' "$PACKAGED_STUB" >"$T/stub/session-inner"
        chmod 755 "$T/stub/session-inner"
    fi
}
OUT=
ELAPSED=0
run() { # run [--no-finalize] [VAR=value...]: the copy in a clean environment
    local finalize=(UWSM_FINALIZE_VARNAMES="WAYLAND_DISPLAY DISPLAY")
    if [[ ${1:-} == --no-finalize ]]; then
        finalize=()
        shift
    fi
    rm -f -- "$T/notify.log" "$T/home/.local/state/hypxrland/launch-failure.log"
    local start=$SECONDS
    OUT=$(env -i HOME="$T/home" PATH="$BASE_PATH" NOTIFY_LOG="$T/notify.log" \
        HYPXRVA_DRIVERS_PATH="$T/va" "${finalize[@]}" "$@" "$INNER" 2>&1) || true
    ELAPSED=$((SECONDS - start))
    printf '%s\n' "$OUT" | sed 's/^/       | /'
}
expect_xr() {
    check "execs start-hyprland --path <build> -- --config <conf>" \
        test "$(grep -E '^(EXEC|ARG)' <<<"$OUT")" = "EXEC start-hyprland argc=5
ARG [--path]
ARG [$T/wt/build/Hyprland]
ARG [--]
ARG [--config]
ARG [$T/conf/xr.lua]"
    check "HYPXRLAND_SESSION=1" has_line "$OUT" "ENV HYPXRLAND_SESSION=1"
    local xr_path="$T/wt/build/bin"
    [[ -d /usr/lib/hypxrland ]] && xr_path="$xr_path:/usr/lib/hypxrland"
    check "PATH has the fishfood bin dir first" has_line "$OUT" "ENV PATH=$xr_path:$BASE_PATH"
}
expect_fallback() { # expect_fallback <stub name> <reason substring>
    check "execs $1 with no arguments" has_line "$OUT" "EXEC $1 argc=0"
    check "environment untouched" test "$(grep '^ENV' <<<"$OUT")" = "ENV HYPXRLAND_SESSION=<unset>
ENV LIBVA_DRIVER_NAME=<unset>
ENV LIBVA_DRIVERS_PATH=<unset>
ENV UWSM_FINALIZE_VARNAMES=WAYLAND_DISPLAY DISPLAY
ENV PATH=$BASE_PATH"
    local log="$T/home/.local/state/hypxrland/launch-failure.log"
    check "failure log names the reason" grep -qF -- "$2" "$log"
    local i
    for i in 1 2 3 4 5 6 7 8 9 10; do
        [[ -s $T/notify.log ]] && break
        /usr/bin/sleep 0.2
    done
    check "critical notification sent" grep -qF -- "$2" "$T/notify.log"
}

echo "== good build, hypxrva present"
set_bin "$GOOD_STUB"
set_packaged on
run
expect_xr
check "LIBVA_* exported" has_line "$OUT" "ENV LIBVA_DRIVERS_PATH=$T/va"
check "LIBVA_DRIVER_NAME=hypxr" has_line "$OUT" "ENV LIBVA_DRIVER_NAME=hypxr"
check "UWSM_FINALIZE_VARNAMES appended" has_line "$OUT" \
    "ENV UWSM_FINALIZE_VARNAMES=WAYLAND_DISPLAY DISPLAY HYPXRLAND_SESSION LIBVA_DRIVER_NAME LIBVA_DRIVERS_PATH"

echo "== good build, no hypxrva, no prior UWSM_FINALIZE_VARNAMES"
run --no-finalize HYPXRVA_DRIVERS_PATH="$T/nova"
expect_xr
check "LIBVA_* not exported" has_line "$OUT" "ENV LIBVA_DRIVER_NAME=<unset>"
check "UWSM_FINALIZE_VARNAMES=HYPXRLAND_SESSION" has_line "$OUT" "ENV UWSM_FINALIZE_VARNAMES=HYPXRLAND_SESSION"

# Optional: a real compositor build (its real ldd + --version, which only prints the version).
if [[ -n ${FISHFOOD_TEST_REAL_BIN:-} ]]; then
    echo "== real build $FISHFOOD_TEST_REAL_BIN"
    set_bin --link "$FISHFOOD_TEST_REAL_BIN"
    run
    expect_xr
fi

echo "== missing binary, packaged session-inner present"
set_bin --missing
run
expect_fallback session-inner "missing or not executable"

echo "== missing binary, no packaged session-inner"
set_packaged off
run
expect_fallback start-hyprland "missing or not executable"

echo "== truncated binary"
set_packaged on
head -c 200 /usr/bin/true >"$T/trunc"
set_bin --file "$T/trunc"
run
expect_fallback session-inner "--version failed"

if command -v cc >/dev/null; then
    echo "== binary with a missing shared library"
    echo 'int ffnope(void) { return 0; }' | cc -shared -fPIC -x c - -o "$T/libffnope.so"
    echo 'int ffnope(void); int main(void) { return ffnope(); }' |
        cc -x c - -o "$T/needslib" -L"$T" -lffnope
    rm -f -- "$T/libffnope.so"
    set_bin --file "$T/needslib"
    run
    expect_fallback session-inner "libffnope.so => not found"
else
    echo "  skip missing-library case (no cc)"
fi

echo "== unreadable config"
set_bin "$GOOD_STUB"
chmod 000 "$T/conf/xr.lua"
run
expect_fallback session-inner "is not readable"
chmod 644 "$T/conf/xr.lua"

echo "== missing config, no packaged session-inner"
set_packaged off
mv "$T/conf/xr.lua" "$T/conf/xr.lua.away"
run
expect_fallback start-hyprland "is not readable"
mv "$T/conf/xr.lua.away" "$T/conf/xr.lua"

echo "== --version hangs"
set_packaged on
set_bin '#!/bin/sh
exec /usr/bin/sleep 60'
run
expect_fallback session-inner "--version hung"
check "timed out after ~10s (took ${ELAPSED}s)" test "$ELAPSED" -ge 9 -a "$ELAPSED" -le 13

echo "== --version hangs and ignores SIGTERM"
set_bin '#!/bin/sh
trap "" TERM
/usr/bin/sleep 60'
run
expect_fallback session-inner "--version hung"
check "killed after ~12s (took ${ELAPSED}s)" test "$ELAPSED" -ge 11 -a "$ELAPSED" -le 15

echo
if ((FAILS)); then
    echo "FAILED: $FAILS check(s)"
    exit 1
fi
echo "all checks passed"
