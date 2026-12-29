#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
mkdir -p out
# Windows: MSYS2 CLANG64 (packages in packaging/windows/README.md). The GPU library is static
# there and CMake links gow3-probe.exe as well; Clang IR PGO is described below, LTO off by default.
case $(uname -s) in
MINGW*|MSYS*)
    # shellcheck source=msys2-env.sh
    source ./msys2-env.sh
    for tool in clang clang++ cmake ninja pkg-config; do
        command -v "$tool" >/dev/null || { echo "Need $tool from MSYS2 CLANG64 (packaging/windows/README.md)." >&2; exit 1; }
    done
    # GOW3_PGO: off, generate (instrumented training build), use (validated profile from pgo/),
    # or empty/auto = use when pgo/merged.profdata exists, else off. Profiles and stamps live
    # under ignored pgo/ and out/pgo/; keep them local unless a representative run was verified.
    # Profile validation ideas adapted from Mevlock's PGO commits in Supermedo/uncharted_pc
    # (6b41e7c, df8edb6, d34ca2b, 3c99d11; GPL-2.0-or-later).
    pgo=${GOW3_PGO:-auto}
    if [[ $pgo == auto ]]; then
        if [[ -f pgo/merged.profdata ]]; then pgo=use; else pgo=off; fi
    fi
    case $pgo in
        off|generate|use) ;;
        *) echo "GOW3_PGO must be off, generate, use or auto (got '$pgo')." >&2; exit 1 ;;
    esac
    python_bin=${PYTHON:-}
    if [[ -z $python_bin ]]; then
        python_bin=$(command -v python3 || command -v python || true)
    fi
    mkdir -p out pgo
    pgo_win_dir=$(cygpath -m "$PWD/pgo" 2>/dev/null || printf '%s' "$PWD/pgo")
    if [[ $pgo == use ]]; then
        if [[ -z $python_bin ]]; then
            echo 'PGO validation needs Python 3: install MSYS2 python or set PYTHON.' >&2
            exit 1
        fi
        profile=${GOW3_PGO_PROFILE:-pgo/merged.profdata}
        profile_native=$(cygpath -m "$profile" 2>/dev/null || printf '%s' "$profile")
        if [[ ! -f $profile && ! -f $profile_native ]]; then
            echo "GOW3_PGO=use needs $profile; record it with GOW3_PGO=generate and tools/pgo_profile.py merge." >&2
            exit 1
        fi
        prepare_args=(prepare "$profile_native" --out-dir out/pgo --clangxx clang++)
        if [[ ${GOW3_PGO_REQUIRE_METADATA:-0} == 1 ]]; then
            prepare_args+=(--require-metadata)
        fi
        if [[ ${GOW3_PGO_ALLOW_COMPILER_MISMATCH:-0} == 1 ]]; then
            prepare_args+=(--allow-compiler-mismatch)
        fi
        prepared=$("$python_bin" tools/pgo_profile.py "${prepare_args[@]}") || {
            echo 'PGO profile validation failed; not building with an untrusted or mismatched profile.' >&2
            exit 1
        }
        # CMake and clang need an absolute native path, not MSYS2's /d/... path.
        pgo_profile=$(cygpath -m "$PWD/$prepared" 2>/dev/null || printf '%s' "$PWD/$prepared")
    fi
    if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ||
          ! -f gpu/third_party/xbyak/xbyak/xbyak.h ||
          ! -f third_party/RecompAchievements/sdk/CMakeLists.txt ]]; then
        git submodule update --init --recursive
    fi
    # tools/build-local.ps1 sets GOW3_SKIP_FSR_PATCHES=1 when its patch-series stamp proves the
    # submodule already carries this exact patch set; stacked patches can overlap later context,
    # so per-patch reverse checks are not reliable on an already-patched local worktree.
    if [[ ${GOW3_SKIP_FSR_PATCHES:-0} != 1 ]]; then
        for patch in gpu/patches/fsr-vulkan/*.patch; do
            if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
                git -C gpu/third_party/fsr-vulkan apply "$PWD/$patch"
            fi
        done
    fi
    cmake_args=(-S gpu -B out/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGOW3_PGO="$pgo"
        -DGOW3_LTO="${GOW3_LTO:-OFF}" -DGOW3_PGO_DIR="$pgo_win_dir"
        -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++)
    if [[ $pgo == use ]]; then
        cmake_args+=(-DGOW3_PGO_PROFILE="$pgo_profile")
    fi
    cmake "${cmake_args[@]}" >/dev/null
    echo "GPU library and loader: LTO ${GOW3_LTO:-OFF}, PGO $pgo"
    if [[ $pgo == generate ]]; then
        echo "PGO training: this is an instrumented runtime. Run representative gameplay with"
        echo "  LLVM_PROFILE_FILE=$pgo_win_dir/train-%p.profraw"
        echo "set in the environment (snapshots are written every 30 s and at normal exit; %p keeps"
        echo "processes apart), then merge them with tools/pgo_profile.py merge (see --help)."
    fi
    target=${GOW3_TARGET:-gow3-probe}
    if [[ $target != gow3-probe && $target != gow3gpu ]]; then
        echo "GOW3_TARGET must be gow3-probe or gow3gpu (got '$target')." >&2
        exit 2
    fi
    if [[ $target == gow3gpu ]]; then
        if ! ninja -C out/gpu gow3gpu > out/gpu-build.log 2>&1; then
            grep -v '^\[' out/gpu-build.log | tail -40 >&2
            echo 'Build failed (full log: out/gpu-build.log)' >&2; exit 1
        fi
        echo "Built GPU library $PWD/out/gpu/libgow3gpu.a"
        exit 0
    fi
    if ! ninja -C out/gpu gow3-probe gow3-gpu-capabilities > out/gpu-build.log 2>&1; then
        grep -v '^\[' out/gpu-build.log | tail -40 >&2
        echo 'Build failed (full log: out/gpu-build.log)' >&2; exit 1
    fi
    cp out/gpu/gow3-probe.exe out/gpu/gow3-gpu-capabilities.exe out/
    mkdir -p out/hdr
    cp hdr/*.spv out/hdr/
    if [[ $pgo == use ]]; then
        # How far the code moved from the profile: Clang's per-file warnings for functions whose
        # code changed (hash mismatch) or that are new (no profile data). A clean/full build gives
        # the whole picture; the threshold stops a mostly-unmatched profile from shipping silently.
        max_unmatched=${GOW3_PGO_MAX_UNMATCHED-10}
        check_args=(check-log --log out/gpu-build.log --profile "$profile_native")
        if [[ -n $max_unmatched ]]; then
            check_args+=(--max-unmatched "$max_unmatched")
        fi
        if ! "$python_bin" tools/pgo_profile.py "${check_args[@]}"; then
            echo 'PGO profile check failed; not producing a PGO build from this profile.' >&2
            exit 1
        fi
    fi
    echo "Built $PWD/out/gow3-probe.exe"
    exit 0
    ;;
esac
if [[ -z ${CC:-} ]]; then
    CC=$(command -v cc || command -v gcc || true)
    if [[ -z $CC ]]; then
        for candidate in /nix/store/*-gcc-wrapper-*/bin/gcc; do
            if [[ -x $candidate ]]; then CC=$candidate; break; fi
        done
    fi
fi
if [[ -z ${CC:-} ]]; then echo 'Install GCC/Clang or set CC.' >&2; exit 1; fi
# Dependencies come from pkg-config (Vulkan loader/headers, SDL3). On NixOS the
# environment is provided by shell.nix; re-enter it automatically if needed.
if ! { command -v pkg-config >/dev/null && pkg-config --exists vulkan sdl3 && command -v cmake >/dev/null && command -v ninja >/dev/null; }; then
    if [[ -z ${GOW3_IN_NIX_SHELL:-} ]] && command -v nix-shell >/dev/null; then
        exec env GOW3_IN_NIX_SHELL=1 nix-shell shell.nix --run "bash build.sh $*"
    fi
    echo 'Need pkg-config with vulkan and sdl3, cmake and ninja (see shell.nix).' >&2; exit 1
fi
read -r -a includes <<< "$(pkg-config --cflags vulkan sdl3 libavcodec libavutil libswscale)"
read -r -a libraries <<< "$(pkg-config --libs vulkan sdl3 libavcodec libavutil libswscale)"
# GPU library (shadPS4 video core + drivers), built by CMake into out/gpu/libgow3gpu.so.
# GOW3_PGO: generate (instrumented build that writes pgo/ while the game runs), use, off.
# Default: use the profile in pgo/ when there is one. GOW3_LTO=OFF disables link-time optimization.
pgo=${GOW3_PGO:-}
if [[ -z $pgo ]]; then
    if [[ -n $(find pgo -name '*.gcda' -print -quit 2>/dev/null) ]]; then pgo=use; else pgo=off; fi
fi
mkdir -p pgo
# Submodules (git clone --recursive, or: git submodule update --init) and this port's changes
# to FSR-Vulkan (gpu/patches/fsr-vulkan), applied to its working tree once.
if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ||
      ! -f third_party/RecompAchievements/sdk/CMakeLists.txt ]]; then
    git submodule update --init --recursive
fi
for patch in gpu/patches/fsr-vulkan/*.patch; do
    if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
        git -C gpu/third_party/fsr-vulkan apply "$PWD/$patch"
    fi
done
cmake -S gpu -B out/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGOW3_PGO="$pgo" \
    -DGOW3_LTO="${GOW3_LTO:-ON}" -DGOW3_PGO_DIR="$PWD/pgo" >/dev/null
echo "GPU library: PGO $pgo, LTO ${GOW3_LTO:-ON}"
# A failed GPU build must stop here: an older libgow3gpu.so would otherwise be used silently.
if ! ninja -C out/gpu gow3gpu > out/gpu-build.log 2>&1; then
    grep -v '^\[' out/gpu-build.log | tail -40 >&2
    echo 'GPU library build failed (full log: out/gpu-build.log)' >&2; exit 1
fi
# $ORIGIN/gpu: packaged copies keep the library next to the binary without patching it.
gpu=(-Lout/gpu -lgow3gpu -Wl,-rpath,'$ORIGIN/gpu' -Wl,-rpath,"$PWD/out/gpu" -rdynamic)
runtime=(src/runtime*.c)
# Third-party decoders: compiled once, without this project's -Werror policy.
atrac9=(third_party/LibAtrac9/C/src/*.c)
if [[ ! -f out/libatrac9.a || -n $(find third_party/LibAtrac9/C/src -newer out/libatrac9.a -name '*.c') ]]; then
    rm -rf out/atrac9 && mkdir -p out/atrac9
    for source in "${atrac9[@]}"; do "$CC" -std=c99 -O2 -g -w -c "$source" -o "out/atrac9/$(basename "${source%.c}").o"; done
    ar rcs out/libatrac9.a out/atrac9/*.o
fi
# Recomp Achievements (src/runtime_achievements.c), the same way.
rl=third_party/RecompAchievements/sdk
if [[ ! -f out/librl_achievements.a || -n $(find "$rl" -newer out/librl_achievements.a -name '*.[ch]') ]]; then
    rm -rf out/rl_achievements out/librl_achievements.a && mkdir -p out/rl_achievements
    for source in "$rl"/src/*.c "$rl"/third_party/cjson/cJSON.c "$rl"/third_party/rcheevos/src/{runtime,util}/*.c; do
        "$CC" -O2 -g -w -pthread -DRC_DISABLE_LUA -I"$rl/include" -I"$rl/third_party/cjson" \
            -I"$rl/third_party/rcheevos/include" -I"$rl/third_party/rcheevos/src" \
            -c "$source" -o "out/rl_achievements/$(basename "${source%.c}").o"
    done
    ar rcs out/librl_achievements.a out/rl_achievements/*.o
fi
includes+=("-I$rl/include")
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -no-pie "${includes[@]}" -I. -Isrc src/probe.c "${runtime[@]}" src/cpu_check.c src/vulkan_smoke.c out/libatrac9.a out/librl_achievements.a -lm "${gpu[@]}" "${libraries[@]}" -o out/gow3-probe
echo "Built $PWD/out/gow3-probe"
# GPU check for run.sh (live_resolution=auto): links only the Vulkan loader.
"$CC" -std=c11 -O2 -Wall -Wextra -Werror tools/gpu_capabilities.c "${libraries[@]}" -o out/gow3-gpu-capabilities
if [[ ${1:-} == --test ]]; then
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad.c "${libraries[@]}" -o out/pad-test
    out/pad-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_gyro.c -lm -o out/gyro-test
    out/gyro-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_qte_hold.c -o out/qte-hold-test
    out/qte-hold-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad_gyro.c "${libraries[@]}" -o out/pad-gyro-test
    out/pad-gyro-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "-I$rl/include" -I. -Isrc tests/test_runtime.c "${runtime[@]}" out/libatrac9.a out/librl_achievements.a -lm "${gpu[@]}" "${libraries[@]}" -o out/runtime-test
    out/runtime-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -Isrc tests/test_file_mods.c -o out/file-mods-test
    out/file-mods-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "-I$rl/include" -I. -Isrc tests/test_sema.c "${runtime[@]}" out/libatrac9.a out/librl_achievements.a -lm "${gpu[@]}" "${libraries[@]}" -o out/sema-test
    out/sema-test
    "$CC" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_content.c src/runtime_content.c -o out/content-test
    out/content-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_mp3.c src/runtime_mp3.c out/libatrac9.a -lm "${libraries[@]}" -o out/mp3-test
    out/mp3-test tests/data/sine.mp3
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_videodec.c "${libraries[@]}" -o out/videodec-test
    out/videodec-test tests/data/tiny.h264
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_services.c -o out/services-test
    out/services-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "-I$rl/include" -I. -Isrc tests/test_achievements.c -o out/achievements-test
    out/achievements-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_crash_report.c src/runtime_crash.c -o out/crash-report-test
    out/crash-report-test
fi
