#!/usr/bin/env bash
# truss — single entry point for building, testing and installing truss.
# Plain C++26 compiler (clang++ or g++); no build system required (truss builds
# itself via ./truss once built). All generated output lives under build/.
#
# Typical flow:
#   ./setup.sh build && ./truss debug && ./truss test
#
# build & install:
#   ./setup.sh build              libtruss.a + BMIs (reused when fresh) + ./truss
#   ./setup.sh install [prefix]   install -O3 truss CLI + truss_all.hpp (default ~/.local; any C++26 compiler)
#   ./setup.sh dist               portable truss binary (static libstdc++) -> build/dist/bin/truss
#   ./setup.sh clean              delete all generated output
#
# tests (also run together by `test`):
#   ./setup.sh test               unit + examples + installed + amalgam
#   ./setup.sh unit               doctest suite, ASan/UBSan
#   ./setup.sh examples           every example flow, end to end
#   ./setup.sh installed          the installed-tool flow against a staged prefix
#   ./setup.sh amalgam            single-header drop-in: build + compile/run fixture
#
# development:
#   ./setup.sh bootstrap          library + BMIs only (build/bootstrap/; `build` calls it)
#   ./setup.sh bench              build-system benchmarks (build/bench/)
#   ./setup.sh docs               Doxygen reference (build/docs/)
#
# Env overrides: CXX (default g++, falling back to c++/clang++),
#                CC (default gcc/clang/cc matching CXX),
#                TRUSS_STDLIB (default|libstdc++|libc++; emitted as -stdlib= on clang,
#                              GCC always uses libstdc++ and rejects libc++),
#                VCPKG_ROOT (required for the vcpkg example).
set -euo pipefail
INVOCATION_DIR=$(pwd)
cd "$(dirname "$0")"

usage() {
    # print the header comment block, robust to header edits (no fixed line range)
    awk 'NR > 1 && $0 !~ /^#/ && $0 !~ /^$/ { exit } NR > 1 { print }' "$0" | sed 's/^# \{0,1\}//'
}
if [ -z "${CXX:-}" ]; then
    if command -v g++ >/dev/null 2>&1; then
        CXX=g++
    elif command -v c++ >/dev/null 2>&1; then
        CXX=c++
    elif command -v clang++ >/dev/null 2>&1; then
        CXX=clang++
    else
        CXX=g++
    fi
fi

cxx_is_clang() {
    "$CXX" --version 2>/dev/null | grep -qi 'clang'
}

if [ -z "${CC:-}" ]; then
    if cxx_is_clang && command -v clang >/dev/null 2>&1; then
        CC=clang
    elif command -v gcc >/dev/null 2>&1; then
        CC=gcc
    elif command -v cc >/dev/null 2>&1; then
        CC=cc
    elif command -v clang >/dev/null 2>&1; then
        CC=clang
    else
        CC=gcc
    fi
fi

STDLIB_FLAGS=()
INSTALL_STDLIB_FLAGS=()
CLANG_WARN_FLAGS=()
if cxx_is_clang; then
    CLANG_WARN_FLAGS=(-Qunused-arguments)
    MOD_STDLIB="${TRUSS_STDLIB:-libc++}"
    if [ -n "$MOD_STDLIB" ] && [ "$MOD_STDLIB" != "default" ]; then
        STDLIB_FLAGS=(-stdlib="$MOD_STDLIB")
    fi
    if [ -n "${TRUSS_STDLIB:-}" ] && [ "$TRUSS_STDLIB" != "default" ]; then
        INSTALL_STDLIB_FLAGS=(-stdlib="$TRUSS_STDLIB")
    fi
else
    if [ -n "${TRUSS_STDLIB:-}" ] && [ "$TRUSS_STDLIB" != "default" ] && [ "$TRUSS_STDLIB" != "libstdc++" ]; then
        echo "setup: '$CXX' does not support TRUSS_STDLIB=$TRUSS_STDLIB (use 'libstdc++' or 'default')" >&2
        exit 1
    fi
fi
OUT="build/bootstrap"
BMI="$OUT/bmi"
OBJ="$OUT/obj"

# Same language settings as truss's own self-host build: C++26 (dev/bootstrap uses -g -O1).
CXXFLAGS=(-std=c++26 "${STDLIB_FLAGS[@]}" -g -O1 -Wall -Wextra "${CLANG_WARN_FLAGS[@]}")
# Release flags for installed / distribution artifacts (-O3, no debug bloat).
RELEASE_CXXFLAGS=(-std=c++26 "${STDLIB_FLAGS[@]}" -O3 -DNDEBUG -Wall -Wextra "${CLANG_WARN_FLAGS[@]}")
# samurai is vendored (documented patches only): C17, no warnings, POSIX feature macros.
CFLAGS=(-std=gnu17 -g -O1 -w -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L)
RELEASE_CFLAGS=(-std=gnu17 -O3 -DNDEBUG -w -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L)

write_gcc_module_map() {
    local bmi_abs="$1"
    [[ "$bmi_abs" == /* ]] || bmi_abs="$PWD/$bmi_abs"
    printf 'truss:api %s/truss_api.gcm\ntruss:impl %s/truss_impl.gcm\ntruss %s/truss.gcm\n' \
        "$bmi_abs" "$bmi_abs" "$bmi_abs" > "$bmi_abs/module.map"
}

# consumer flags: a project compiles its build script against the bootstrap BMI
# (Clang: -fmodule-file for primary + :api; GCC: -fmodules + module mapper)
consumer_flags() {
    if cxx_is_clang; then
        printf '%s\n' \
            "-fmodule-file=truss=$BMI/truss.pcm" \
            "-fmodule-file=truss:api=$BMI/truss_api.pcm"
    else
        printf '%s\n' \
            "-fmodules" \
            "-fmodule-mapper=$PWD/$BMI/module.map"
    fi
}

need_cxx() {
    command -v "$CXX" >/dev/null 2>&1 || { echo "setup: '$CXX' not found (C++26 compiler required)" >&2; exit 1; }
}

need_tools() {
    need_cxx
    command -v "$CC" >/dev/null 2>&1 || { echo "setup: '$CC' not found (C compiler required)" >&2; exit 1; }
}

job() { printf '  %s\n' "$*"; "$@"; }

# --- bootstrap: libtruss.a + module BMIs with plain $CXX ----------------------
cmd_bootstrap() {
    # serialize against a concurrent `./setup.sh` (or a self-rebuild spawning
    # `setup.sh build`): the body wipes and recreates $OUT
    mkdir -p build
    if command -v flock >/dev/null 2>&1; then
        ( flock 9; _cmd_bootstrap_impl ) 9>"build/.bootstrap.lock"
    else
        _cmd_bootstrap_impl
    fi
}

_build_truss_lib_into() {
    local dest="$1"
    local mode="${2:-dev}"
    local bmi="$dest/bmi"
    local obj="$dest/obj"
    local cxxf=("${CXXFLAGS[@]}")
    local cf=("${CFLAGS[@]}")
    if [ "$mode" = "release" ]; then
        cxxf=("${RELEASE_CXXFLAGS[@]}")
        cf=("${RELEASE_CFLAGS[@]}")
    fi
    need_tools
    rm -rf "$dest"
    mkdir -p "$bmi" "$obj"

    if cxx_is_clang; then
        # module interface units (order: api -> impl -> primary)
        job "$CXX" -c src/api.cppm   "${cxxf[@]}" \
            -fmodule-output="$bmi/truss_api.pcm" -o "$obj/api.o"
        job "$CXX" -c src/impl.cppm  "${cxxf[@]}" \
            -fmodule-file="truss:api=$bmi/truss_api.pcm" \
            -fmodule-output="$bmi/truss_impl.pcm" -o "$obj/impl.o"
        job "$CXX" -c src/truss.cppm "${cxxf[@]}" \
            -fmodule-file="truss:api=$bmi/truss_api.pcm" \
            -fmodule-file="truss:impl=$bmi/truss_impl.pcm" \
            -fmodule-output="$bmi/truss.pcm" -o "$obj/truss.o"

        # module implementation units
        for src in src/core/*.cpp; do
            job "$CXX" -c "$src" "${cxxf[@]}" -Ivendor/samurai -Ivendor \
                -fmodule-file="truss=$bmi/truss.pcm" \
                -fmodule-file="truss:api=$bmi/truss_api.pcm" \
                -fmodule-file="truss:impl=$bmi/truss_impl.pcm" \
                -o "$obj/$(basename "${src%.cpp}").o"
        done
    else
        # GCC modules: mapper pins all three .gcm files; -x c++ is needed for .cppm
        write_gcc_module_map "$bmi"
        local gmod=(-fmodules -fmodule-mapper="$PWD/$bmi/module.map")
        job "$CXX" -c -x c++ src/api.cppm   "${cxxf[@]}" "${gmod[@]}" -o "$obj/api.o"
        job "$CXX" -c -x c++ src/impl.cppm  "${cxxf[@]}" "${gmod[@]}" -o "$obj/impl.o"
        job "$CXX" -c -x c++ src/truss.cppm "${cxxf[@]}" "${gmod[@]}" -o "$obj/truss.o"

        for src in src/core/*.cpp; do
            job "$CXX" -c "$src" "${cxxf[@]}" "${gmod[@]}" -Ivendor/samurai -isystem vendor \
                -o "$obj/$(basename "${src%.cpp}").o"
        done
    fi

    # vendored samurai (samu.c excluded: its main() is replaced by the shim)
    for src in vendor/samurai/*.c src/samu/shim.c; do
        [ "$(basename "$src")" = samu.c ] && continue
        job "$CC" -c "$src" "${cf[@]}" -Ivendor/samurai -o "$obj/samu_$(basename "${src%.c}").o"
    done

    ar rcs "$dest/libtruss.a" "$obj"/*.o
    printf '%s|%s\n' "$CXX" "${STDLIB_FLAGS[*]}" > "$dest/.toolchain"
    local bmi_ext="pcm"
    cxx_is_clang || bmi_ext="gcm"
    echo "setup: built $dest/libtruss.a + $dest/bmi/truss.$bmi_ext ($mode)"
}

_cmd_bootstrap_impl() {
    _build_truss_lib_into "$OUT" dev
}

# Copy the bootstrap outputs a command consumes into $1, under the bootstrap
# lock: the caller then works from a stable private copy even if another
# `./setup.sh` starts a fresh bootstrap concurrently.
snapshot_bootstrap() {
    local dest="$1"
    rm -rf "$dest"; mkdir -p "$dest"
    mkdir -p build
    local _copy_snap='
        cp "$OUT/libtruss.a" "$dest/"
        if cxx_is_clang; then
            cp "$OUT"/bmi/*.pcm "$dest/"
        else
            cp "$OUT"/bmi/*.gcm "$OUT/bmi/module.map" "$dest/"
        fi
        cp "$OBJ"/samu_*.o "$dest/"
    '
    if command -v flock >/dev/null 2>&1; then
        ( flock 9; eval "$_copy_snap" ) 9>"build/.bootstrap.lock"
    else
        eval "$_copy_snap"
    fi
}

# --- self-host CLI: compile truss.cpp (truss's own build script) --------------
# The library/BMIs are reused when they are newer than every source they were
# built from: editing truss.cpp (or snowballing through ./truss's self-rebuild)
# then costs one translation unit, not the whole bootstrap.
bootstrap_stale() {
    [ -f "$OUT/libtruss.a" ] && [ -f "$OUT/.toolchain" ] || return 0
    local want
    want=$(printf '%s|%s' "$CXX" "${STDLIB_FLAGS[*]}")
    [ "$(cat "$OUT/.toolchain")" = "$want" ] || return 0
    if cxx_is_clang; then
        [ -f "$BMI/truss.pcm" ] && [ -f "$BMI/truss_api.pcm" ] || return 0
    else
        [ -f "$BMI/truss.gcm" ] && [ -f "$BMI/truss_api.gcm" ] && [ -f "$BMI/module.map" ] || return 0
    fi
    [ -n "$(find src vendor/samurai src/samu -type f \
        \( -name '*.cpp' -o -name '*.cppm' -o -name '*.c' -o -name '*.h' \) \
        -newer "$OUT/libtruss.a" -print -quit)" ]
}

cmd_build() {
    if bootstrap_stale; then
        cmd_bootstrap
    else
        echo "setup: reusing $OUT/libtruss.a + BMIs (sources unchanged)"
    fi
    mapfile -t flags < <(consumer_flags)
    mkdir -p "$INVOCATION_DIR/build"
    local depfile="$INVOCATION_DIR/build/truss.d"
    job "$CXX" -std=c++26 "${STDLIB_FLAGS[@]}" "${flags[@]}" -MMD -MF "$depfile" \
        "$PWD/truss.cpp" "$OUT/libtruss.a" -o "$INVOCATION_DIR/truss"
    # second depfile rule: the truss artifacts the executable was built against,
    # so a rebuilt lib/BMI also invalidates ./truss
    local bmi_ext="pcm"
    cxx_is_clang || bmi_ext="gcm"
    printf 'truss: %s %s %s\n' \
        "$PWD/$BMI/truss.$bmi_ext" "$PWD/$BMI/truss_api.$bmi_ext" "$PWD/$OUT/libtruss.a" >> "$depfile"
    echo "setup: built $INVOCATION_DIR/truss — run './truss debug' to build truss with truss"
}

# --- unit tests (doctest; truss lib compiled with ASan/UBSan) -----------------
cmd_unit() {
    need_tools
    cmd_bootstrap
    # per-process scratch: two `./setup.sh unit` runs (or one racing a
    # self-rebuild) must never delete each other's objects mid-compile
    local TOBJ="build/unit-obj.$$" UBMI="build/unit-bmi.$$" TBIN="build/truss-tests.$$"
    local SNAP="build/unit-snap.$$"
    trap "rm -rf '$TOBJ' '$UBMI' '$TBIN' '$SNAP'" EXIT
    rm -rf "$TOBJ" "$UBMI"; mkdir -p "$TOBJ" "$UBMI"
    snapshot_bootstrap "$SNAP"
    cp "$SNAP"/samu_*.o "$TOBJ"/
    local SAN=(-fsanitize=address,undefined)
    # BMIs are regenerated WITH sanitizers: inline libc++ bodies baked into a
    # non-ASan BMI have no-op container annotations; mixing them with
    # ASan-instantiated ones poisons buffers that never get unpoisoned
    if cxx_is_clang; then
        job "$CXX" -c src/api.cppm   "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all \
            -fmodule-output="$UBMI/truss_api.pcm" -o "$TOBJ/iface_api.o"
        job "$CXX" -c src/impl.cppm  "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all \
            -fmodule-file="truss:api=$UBMI/truss_api.pcm" \
            -fmodule-output="$UBMI/truss_impl.pcm" -o "$TOBJ/iface_impl.o"
        job "$CXX" -c src/truss.cppm "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all \
            -fmodule-file="truss:api=$UBMI/truss_api.pcm" \
            -fmodule-file="truss:impl=$UBMI/truss_impl.pcm" \
            -fmodule-output="$UBMI/truss.pcm" -o "$TOBJ/iface_truss.o"
        # truss implementation units recompiled with sanitizers against the ASan BMIs
        for src in src/core/*.cpp; do
            job "$CXX" -c "$src" "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all -Ivendor/samurai -Ivendor \
                -fmodule-file="truss=$UBMI/truss.pcm" \
                -fmodule-file="truss:api=$UBMI/truss_api.pcm" \
                -fmodule-file="truss:impl=$UBMI/truss_impl.pcm" \
                -o "$TOBJ/$(basename "${src%.cpp}").o"
        done
        # test units (module truss; implementation units + doctest main TU)
        for src in tests/unit/*.cpp; do
            job "$CXX" -c "$src" "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all \
                -Itests -Ivendor/samurai -Ivendor \
                -fmodule-file="truss=$UBMI/truss.pcm" \
                -fmodule-file="truss:api=$UBMI/truss_api.pcm" \
                -fmodule-file="truss:impl=$UBMI/truss_impl.pcm" \
                -o "$TOBJ/test_$(basename "${src%.cpp}").o"
        done
    else
        write_gcc_module_map "$UBMI"
        local gmod=(-fmodules -fmodule-mapper="$PWD/$UBMI/module.map")
        job "$CXX" -c -x c++ src/api.cppm   "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all "${gmod[@]}" -o "$TOBJ/iface_api.o"
        job "$CXX" -c -x c++ src/impl.cppm  "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all "${gmod[@]}" -o "$TOBJ/iface_impl.o"
        job "$CXX" -c -x c++ src/truss.cppm "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all "${gmod[@]}" -o "$TOBJ/iface_truss.o"
        for src in src/core/*.cpp; do
            job "$CXX" -c "$src" "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all "${gmod[@]}" \
                -Ivendor/samurai -isystem vendor -o "$TOBJ/$(basename "${src%.cpp}").o"
        done
        for src in tests/unit/*.cpp; do
            job "$CXX" -c "$src" "${CXXFLAGS[@]}" "${SAN[@]}" -fno-sanitize-recover=all "${gmod[@]}" \
                -Itests -Ivendor/samurai -isystem vendor -o "$TOBJ/test_$(basename "${src%.cpp}").o"
        done
    fi
    # link: sanitized interface units + sanitized core + samu + tests
    job "$CXX" "${CXXFLAGS[@]}" "$TOBJ"/*.o \
        -fsanitize=address,undefined -o "$TBIN"
    "$TBIN"
}

# --- examples: compile each example's build script, run its flows -------------
run_example() {
    local ex="$1"; shift
    mapfile -t flags < <(consumer_flags)
    job "$CXX" -std=c++26 "${STDLIB_FLAGS[@]}" "${flags[@]}" \
        "examples/$ex/truss.cpp" "$OUT/libtruss.a" -o "examples/$ex/truss"
    ( cd "examples/$ex" && ./truss "$@" )
}

cmd_examples() {
    cmd_bootstrap
    run_example hello test
    run_example hello task stats
    ( cd examples/hello && ./truss task list | grep -q "stats  count the files" ) \
        || { echo "setup: './truss task list' did not list 'stats'" >&2; return 1; }
    run_example shared test
    run_example modules test
    run_example fetch test
    run_example conan test
    VCPKG_ROOT="${VCPKG_ROOT:-$HOME/vcpkg}" run_example vcpkg test
    run_example imported run
    run_example imported test
    # `run` builds only the executable it starts: build the graph (and thus
    # the runtime-loaded library) first, then run the host
    run_example dlopen debug
    run_example dlopen run
    run_example cross-host debug
    run_example cross-host run --target gen
    run_example cross-host test
    ( cd examples/cross-host && ./truss test 2>&1 | grep -q "skipped: it was built for a different machine" ) \
        || { echo "setup: cross-host './truss test' did not warn about the skipped cross test" >&2; return 1; }
}

# --- installed-tool flow: stage a prefix (-O3), build against it --------------
build_amalgam_header() {
    need_cxx
    local tool_dir="${1:-$OUT}"
    mkdir -p "$tool_dir"
    job "$CXX" -std=c++26 "${INSTALL_STDLIB_FLAGS[@]}" tools/amalgamate.cpp -o "$tool_dir/amalgamate"
    "./$tool_dir/amalgamate"
}

cmd_install() {
    need_cxx
    command -v ar >/dev/null 2>&1 || { echo "setup: 'ar' not found" >&2; exit 1; }
    # The installed-tool default is the standard user prefix (~/.local), so
    # `truss` lands on PATH (~/.local/bin) instead of inside a checkout.
    local prefix="${1:-$HOME/.local}"
    # A relative prefix is still resolved against the invocation dir
    if [[ "$prefix" != /* ]]; then
        prefix="$INVOCATION_DIR/$prefix"
    fi
    local STAGE="build/install-stage.$$"
    trap "rm -rf '$STAGE'" RETURN
    rm -rf "$STAGE"
    mkdir -p "$STAGE"

    build_amalgam_header "$STAGE"

    local bin_dest="$prefix/bin"
    local share_dest="$prefix/share/truss"
    mkdir -p "$bin_dest" "$share_dest"
    cp "build/dist/truss_all.hpp" "$share_dest/truss_all.hpp"

    # Build the -O3 truss CLI from the amalgamated header + truss.cpp:
    # compiler- and stdlib-agnostic (works with g++ and clang++ on any stdlib).
    job "$CXX" -std=c++26 "${INSTALL_STDLIB_FLAGS[@]}" -O3 -DNDEBUG \
        -x c++ -c "build/dist/truss_all.hpp" -o "$STAGE/truss_all.o"
    ar rcs "$STAGE/libtruss.a" "$STAGE/truss_all.o"
    job "$CXX" -std=c++26 "${INSTALL_STDLIB_FLAGS[@]}" -O3 -DNDEBUG \
        -DTRUSS_USE_AMALGAM -DTRUSS_USE_PREBUILT_LIB -Ibuild/dist \
        truss.cpp "$STAGE/libtruss.a" -o "$bin_dest/truss"

    echo "setup: staged truss_all.hpp into $share_dest"
    echo "setup: installed -O3 truss binary to $bin_dest/truss"
    case ":$PATH:" in
        *":$bin_dest:"*) ;;
        *) echo "setup: note: $bin_dest is not on PATH; add it to run 'truss' from anywhere" ;;
    esac
}

cmd_installed() {
    local prefix="$OUT/prefix"
    cmd_install "$prefix"
    local cli="$PWD/$prefix/bin/truss"
    ( cd examples/installed && "$cli" test )

    # `truss init` from the installed CLI: scaffold (no bootstrap.sh), day-zero
    # compile_commands.json for all targets, build + run its tests via `truss`
    local scratch="$OUT/init-check"
    rm -rf "$scratch"; mkdir -p "$scratch"
    ( cd "$scratch" && "$cli" init demo-app )
    [ ! -e "$scratch/demo-app/bootstrap.sh" ] \
        || { echo "setup: truss init should not generate bootstrap.sh" >&2; return 1; }
    [ -f "$scratch/demo-app/compile_commands.json" ] \
        || { echo "setup: truss init did not generate day-zero compile_commands.json" >&2; return 1; }
    grep -q "src/core/core.cpp" "$scratch/demo-app/compile_commands.json" \
        || { echo "setup: day-zero compile_commands.json missing src/core/core.cpp" >&2; return 1; }
    grep -q "truss.cpp" "$scratch/demo-app/compile_commands.json" \
        || { echo "setup: day-zero compile_commands.json missing truss.cpp" >&2; return 1; }
    ( cd "$scratch/demo-app" && "$cli" test )

    # Release builds must not clobber the Debug compile_commands.json
    local before_cc after_cc
    before_cc=$(cat "$scratch/demo-app/compile_commands.json")
    ( cd "$scratch/demo-app" && "$cli" release )
    after_cc=$(cat "$scratch/demo-app/compile_commands.json")
    [ "$before_cc" = "$after_cc" ] \
        || { echo "setup: release build overwrote Debug compile_commands.json" >&2; return 1; }

    # self-rebuild: an edited truss.cpp is recompiled + re-exec'd via installed truss
    local out
    out=$(cd "$scratch/demo-app" && sleep 1 && touch truss.cpp && "$cli" test 2>&1)
    printf '%s\n' "$out"
    [[ $out == *"rebuilt build/truss from truss.cpp"* ]] \
        || { echo "setup: stale build script was not rebuilt" >&2; return 1; }

    # ... and so is an edited header it includes (listed in build/truss.d, -MMD)
    out=$(cd "$scratch/demo-app" && sleep 1 && echo '// header' > build_extra.hpp \
        && sed -i '1i #include "build_extra.hpp"' truss.cpp && "$cli" test 2>&1)
    [[ $out == *"rebuilt build/truss from truss.cpp"* ]] \
        || { echo "setup: truss.cpp edit (adding a header) was not rebuilt" >&2; return 1; }
    grep -q build_extra.hpp "$scratch/demo-app/build/truss.d" \
        || { echo "setup: build/truss.d does not list the included header" >&2; return 1; }
    out=$(cd "$scratch/demo-app" && sleep 1 && touch build_extra.hpp && "$cli" test 2>&1)
    printf '%s\n' "$out"
    [[ $out == *"rebuilt build/truss from truss.cpp"* ]] \
        || { echo "setup: header change was not rebuilt via build/truss.d" >&2; return 1; }

    # `truss init --vendor`: copies truss_all.hpp for zero-install standalone builds
    ( cd "$scratch" && "$cli" init --vendor vendored-app )
    [ -f "$scratch/vendored-app/truss_all.hpp" ] \
        || { echo "setup: truss init --vendor did not copy truss_all.hpp" >&2; return 1; }
    ( cd "$scratch/vendored-app" && "$CXX" -std=c++26 "${INSTALL_STDLIB_FLAGS[@]}" truss.cpp -o truss && ./truss test )
}

# --- dist: portable truss binary via the self-host graph ------------------------
# truss-dist (truss.cpp) links every dependency + libstdc++/libgcc statically:
# the result only needs glibc at runtime.
cmd_dist() {
    [ -x ./truss ] || cmd_build
    ./truss release --target truss-dist
    local bin
    bin=$(find build/release/bin -name truss-dist -type f -print -quit)
    [ -n "$bin" ] || { echo "setup: truss-dist was not produced" >&2; exit 1; }
    mkdir -p build/dist/bin
    cp "$bin" build/dist/bin/truss
    echo "setup: built build/dist/bin/truss; runtime deps:"
    ldd build/dist/bin/truss || true
}

# --- amalgamation: single-header drop-in --------------------------------------
cmd_amalgam() {
    need_cxx
    build_amalgam_header
    job "$CXX" -std=c++26 "${INSTALL_STDLIB_FLAGS[@]}" -Wall -Wextra -Ibuild/dist \
        examples/amalgam/truss.cpp -o examples/amalgam/truss
    ( cd examples/amalgam && ./truss test )
    # Verify compiler-agnosticism with the opposite compiler family when available
    if cxx_is_clang && command -v g++ >/dev/null 2>&1; then
        job g++ -std=c++26 -Wall -Wextra -Ibuild/dist examples/amalgam/truss.cpp -o examples/amalgam/truss-alt
        ( cd examples/amalgam && ./truss-alt test )
        rm -f examples/amalgam/truss-alt
    elif ! cxx_is_clang && command -v clang++ >/dev/null 2>&1; then
        job clang++ -std=c++26 -Wall -Wextra -Ibuild/dist examples/amalgam/truss.cpp -o examples/amalgam/truss-alt
        ( cd examples/amalgam && ./truss-alt test )
        rm -f examples/amalgam/truss-alt
    fi
}

cmd_test() {
    cmd_unit
    cmd_examples
    cmd_installed
    cmd_amalgam
    echo "setup: all tests passed"
}

# --- benchmarks: truss vs xmake vs make floor (build/bench/) -----------------
median() { printf '%s\n' "$@" | sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}'; }

gen_bench_fixture() {
    local dir="$1"
    rm -rf "$dir"
    mkdir -p "$dir/src/core" "$dir/src/mid" "$dir/src/app"

    # workload: real-ish TUs (STL + template header) so compile time dominates
    cat > "$dir/src/common.hpp" << 'EOF'
#pragma once
#include <string>
#include <vector>
#include <map>
#include <array>
template <class T> struct Box { T v; int score() const { return static_cast<int>(v) * 2 + 1; } };
EOF
    for i in $(seq 0 29); do
        printf '#include "common.hpp"\nint core%d() { Box<int> b{%d}; return b.score(); }\n' "$i" "$i" \
            > "$dir/src/core/core$i.cpp"
    done
    for i in $(seq 0 19); do
        printf 'int core%d();\nint mid%d() { return core%d() + %d; }\n' "$i" "$i" "$i" "$i" \
            > "$dir/src/mid/mid$i.cpp"
    done
    for i in $(seq 0 9); do
        printf 'int mid%d();\nint app%d() { return mid%d() + %d; }\n' "$i" "$i" "$i" "$i" \
            > "$dir/src/app/app$i.cpp"
    done
    printf 'int app0();\nint main() { return app0() > 0 ? 0 : 1; }\n' > "$dir/src/app/main.cpp"

    cat > "$dir/truss.cpp" << 'EOF'
import truss;
int main(int argc, char** argv) {
    truss::Project proj("bench", argc, argv);
    auto& core = proj.add_static_library("core").include_dirs("src").sources_in("src/core");
    auto& mid  = proj.add_static_library("mid").sources_in("src/mid").depends_on(core);
    proj.add_executable("app").sources_in("src/app").depends_on(mid);
    return proj.build() ? 0 : 1;
}
EOF
    cat > "$dir/xmake.lua" << 'EOF'
set_languages("c++23")
target("core"); set_kind("static"); add_includedirs("src"); add_files("src/core/*.cpp")
target("mid");  set_kind("static"); add_files("src/mid/*.cpp"); add_deps("core")
target("app");  set_kind("binary"); add_files("src/app/*.cpp"); add_deps("mid")
EOF
    # make floor: raw toolchain cost, no dep tracking beyond make itself
    local objs=""
    for i in $(seq 0 29); do objs+="obj/core$i.o "; done
    for i in $(seq 0 19); do objs+="obj/mid$i.o "; done
    for i in $(seq 0 9);  do objs+="obj/app$i.o "; done
    objs+="obj/main.o"
    {
        echo "CXX=$CXX"
        echo "CXXFLAGS=-O0 -std=c++23 -Isrc"
        echo "OBJS=$objs"
        echo "all: bin/app"
        echo "bin/app: $objs; mkdir -p bin; \$(CXX) $objs -o \$@"
        for i in $(seq 0 29); do echo "obj/core$i.o: src/core/core$i.cpp; mkdir -p obj; \$(CXX) \$(CXXFLAGS) -c \$< -o \$@"; done
        for i in $(seq 0 19); do echo "obj/mid$i.o: src/mid/mid$i.cpp; mkdir -p obj; \$(CXX) \$(CXXFLAGS) -c \$< -o \$@"; done
        for i in $(seq 0 9);  do echo "obj/app$i.o: src/app/app$i.cpp; mkdir -p obj; \$(CXX) \$(CXXFLAGS) -c \$< -o \$@"; done
        echo "obj/main.o: src/app/main.cpp; mkdir -p obj; \$(CXX) \$(CXXFLAGS) -c \$< -o \$@"
    } > "$dir/Makefile"
}

# timed median of $1 runs of (setup_cmd; build_cmd)
bench_runs() {
    local n="$1" setup="$2" build="$3" t=() s e
    for _ in $(seq "$n"); do
        [ -n "$setup" ] && eval "$setup"
        s=$(date +%s%N); eval "$build" >/dev/null 2>&1 || return 1; e=$(date +%s%N)
        t+=($(( (e - s) / 1000000 )))
    done
    median "${t[@]}"
}

cmd_bench() {
    [ -f "$OUT/libtruss.a" ] || cmd_bootstrap
    local dir="build/bench/fixture"
    gen_bench_fixture "$dir"
    mapfile -t flags < <(consumer_flags)
    job "$CXX" -std=c++26 "${STDLIB_FLAGS[@]}" "${flags[@]}" "$dir/truss.cpp" "$OUT/libtruss.a" -o "$dir/truss" >/dev/null
    [ -f examples/modules/truss ] || job "$CXX" -std=c++26 "${STDLIB_FLAGS[@]}" "${flags[@]}" \
        examples/modules/truss.cpp "$OUT/libtruss.a" -o examples/modules/truss >/dev/null

    echo "bench: 60 TUs (30 core + 20 mid + 10 app), $(nproc) jobs, ms (median)"
    local r_truss_clean r_truss_incr r_truss_noop r_make_clean r_ninja_incr r_modules_touch
    local r_xmake_clean="null" r_xmake_incr="null"
    cd "$dir"
    r_truss_clean=$(bench_runs 3 "rm -rf build" "./truss debug")
    r_truss_incr=$(bench_runs 5 "touch src/core/core7.cpp" "./truss debug")
    r_truss_noop=$(bench_runs 5 "" "./truss debug")
    r_make_clean=$(bench_runs 3 "rm -rf obj bin" "make -j$(nproc)")
    r_ninja_incr=$(bench_runs 5 "touch src/core/core7.cpp" "ninja -n -f build/debug/ninja/build.ninja")
    echo "truss  clean=$r_truss_clean ms  incremental=$r_truss_incr ms  no-op=$r_truss_noop ms"
    echo "make   clean=$r_make_clean ms (floor, no dep tracking)"
    echo "ninja  graph-recompute (dry-run)=$r_ninja_incr ms"
    if command -v xmake >/dev/null 2>&1; then
        xmake f -m debug -y >/dev/null 2>&1
        r_xmake_clean=$(bench_runs 3 "rm -rf build .xmake" "xmake f -m debug -y && xmake")
        r_xmake_incr=$(bench_runs 5 "touch src/core/core7.cpp" "xmake")
        echo "xmake  clean=$r_xmake_clean ms  incremental=$r_xmake_incr ms"
    fi
    # module incrementality baseline (ModulesMode::Auto: one .cppm edit -> whole target)
    r_modules_touch=$(cd ../../../examples/modules && ./truss debug >/dev/null 2>&1
        bench_runs 3 "touch src/math.cppm" "./truss debug")
    echo "modules: touch math.cppm -> rebuild=$r_modules_touch ms (Auto mode: whole target)"
    cat > ../results.json << EOF
{
  "date": "$(date +%F)",
  "fixture": "60 TUs (30 core + 20 mid + 10 app), 2 static libs + exe",
  "jobs": $(nproc),
  "truss_clean_ms": $r_truss_clean,
  "truss_incremental_ms": $r_truss_incr,
  "truss_noop_ms": $r_truss_noop,
  "make_clean_ms": $r_make_clean,
  "ninja_graph_ms": $r_ninja_incr,
  "xmake_clean_ms": $r_xmake_clean,
  "xmake_incremental_ms": $r_xmake_incr,
  "modules_touch_cppm_ms": $r_modules_touch
}
EOF
    echo "setup: bench done (fixture: $dir, results: build/bench/results.json)"
}

cmd_docs() {
    command -v doxygen >/dev/null 2>&1 || { echo "setup: doxygen not found" >&2; exit 1; }
    doxygen Doxyfile
    echo "setup: docs generated in build/docs/html"
}

cmd_clean() {
    rm -rf build/ .xmake/ compile_commands.json truss
    rm -rf examples/*/build examples/*/truss examples/fetch/truss.lock \
           examples/conan/conan.lock examples/vcpkg/vcpkg.json
    echo "setup: cleaned"
}


case "${1:-build}" in
    build)     cmd_build ;;
    bootstrap) cmd_bootstrap ;;
    unit)      cmd_unit ;;
    examples)  cmd_examples ;;
    installed) cmd_installed ;;
    amalgam)   cmd_amalgam ;;
    test)      cmd_test ;;
    install)   shift; cmd_install "${1:-}" ;;
    dist)      cmd_dist ;;
    bench)     cmd_bench ;;
    docs)      cmd_docs ;;
    clean)     cmd_clean ;;
    -h|--help|help) usage ;;
    *) echo "setup: unknown command '$1'" >&2; usage >&2; exit 1 ;;
esac
