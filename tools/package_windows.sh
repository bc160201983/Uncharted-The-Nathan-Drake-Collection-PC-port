#!/usr/bin/env bash
# Builds dist/Uncharted-windows/ and dist/Uncharted-windows.zip: a folder that runs on any Windows
# 10/11 x64 PC with a Vulkan GPU, without Python or MSYS2 installed.
#   Uncharted Launcher.exe   starter (tools/windows_starter) -> python\pythonw.exe launcher\...
#   python\                  Windows Python with Tkinter, Pillow and privatebin (tools/copy_python.py)
#   launcher\ tools\         the launcher and the start script (tools/probe_uncharted.py)
#   gow3_pc\scripts\         the preparation scripts; gow3_pc\out\ the runtime and its DLLs
# No game files ship: each player selects their own copy of the game in the launcher.
# Run after building the runtime (gow3_pc/build.sh), from Git Bash or an MSYS2 CLANG64 shell.
# PYTHON_HOME is a Windows Python 3.10+ with Pillow (default: the `python` on PATH).
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
# The Windows Python (looked up before the CLANG64 tools go first on PATH: MSYS2 has its own).
python=${PYTHON:-python}
python_home=${PYTHON_HOME:-$("$python" -c 'import sys, os; print(os.path.dirname(sys.executable))')}
msys=${MSYS2_ROOT:-/c/msys64}
# Inside the MSYS2 shell (GitHub Actions) its root is "/": without the slash, "$msys/usr" stays a
# local path ("//usr/..." is a network share, each try timed out after ~11 s).
msys=${msys%/}
[[ -d $msys/clang64/bin ]] && export PATH="$msys/clang64/bin:$PATH"
[[ -f gow3_pc/out/gow3-probe.exe ]] || { echo 'Build the runtime first: gow3_pc/build.sh' >&2; exit 1; }

# The package folder and archive. Everything a player keeps inside the package folder (saves,
# settings in probe*.ini, logs, caches, vendor DLL state, game views and the extra-instance
# folders) lives under analysis\; the launcher's own options are in %APPDATA%. Rebuilding the
# package replaces the program files but keeps that folder; the zip never contains it.
package=dist/Uncharted-windows
archive=dist/Uncharted-windows.zip
user_stow=dist/.Uncharted-windows-analysis
stowed=

# Moves the player's tree $1 into $2, creating folders as needed. Files the new package ships
# (the defaults in analysis) give way to the player's files; a default the player lacks is kept.
# Stops at the first error with the files not moved yet still in $1, so nothing is lost.
move_user_tree() {
    local source=$1 target=$2 item name dest
    mkdir -p -- "$target" || return 1
    for item in "$source"/* "$source"/.[!.]* "$source"/..?*; do
        [[ -e $item || -L $item ]] || continue
        name=${item##*/}
        dest=$target/$name
        if [[ -d $item && ! -L $item && -d $dest && ! -L $dest ]]; then
            move_user_tree "$item" "$dest" || return 1
        else
            if [[ -e $dest || -L $dest ]]; then
                rm -rf -- "$dest" || return 1
            fi
            mv -- "$item" "$dest" || return 1
        fi
    done
    rmdir -- "$source" || return 1
}

# Puts the stowed analysis folder back into the package: into the new package after a successful
# install (its fresh defaults give way to the player's files, missing new defaults stay), or into
# a folder recreated for it if the build failed midway. On error the files not moved yet remain
# in $user_stow.
restore_user_data() {
    [[ -n $stowed ]] || return 0
    if [[ ! -d $user_stow ]]; then
        echo "The preserved player data in $user_stow is missing." >&2
        return 1
    fi
    mkdir -p -- "$package" || return 1
    move_user_tree "$user_stow" "$package/analysis" || return 1
    stowed=
}

cleanup() {
    local status=$?
    trap - EXIT INT TERM HUP
    set +e
    if [[ -n $stowed ]]; then
        if restore_user_data; then
            echo "Restored the player's files in $package/analysis after the failed build." >&2
        else
            echo "The player's files could not be fully restored; they are in $user_stow (nothing there was deleted)." >&2
            status=1
        fi
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# A build killed between stowing and restoring leaves the player's folder in $user_stow. Put it
# back if the package has none; otherwise stop rather than merge two copies blindly.
if [[ -e $user_stow || -L $user_stow ]]; then
    if [[ -e $package/analysis || -L $package/analysis ]]; then
        echo "Preserved player data is in $user_stow and $package/analysis also exists;" >&2
        echo 'merge them by hand before rebuilding (nothing was deleted).' >&2
        exit 1
    fi
    stowed=1
    restore_user_data
    echo "Recovered the player's files left in $user_stow by an interrupted build." >&2
fi

stage=dist/stage/Uncharted-windows
rm -rf -- dist/stage
# Never put analysis\ into the package or archive: it is the player's data tree (settings,
# saves, caches). Re-extracting a release archive over an existing install must not overwrite
# or reset anything there. The probe creates the default toggle file on first run if it is missing.
mkdir -p "$stage/gow3_pc/out" "$stage/gow3_pc/scripts" "$stage/tools" "$stage/launcher/assets"

# The runtime without debug information, and every DLL it loads from the CLANG64 tree.
llvm-strip --strip-debug -o "$stage/gow3_pc/out/gow3-probe.exe" gow3_pc/out/gow3-probe.exe
ldd gow3_pc/out/gow3-probe.exe | awk '/clang64/ {print $3}' | sort -u | while read -r dll; do
    cp "$dll" "$stage/gow3_pc/out/"
done

# HDR tone replacement: only the checked-in SPIR-V (its HLSL source stays in the repository; the
# RenoDX license goes with the others below).
mkdir -p "$stage/gow3_pc/out/hdr"
cp gow3_pc/hdr/*.spv "$stage/gow3_pc/out/hdr/"
cp gow3_pc/scripts/*.py "$stage/gow3_pc/scripts/"
cp tools/probe_uncharted.py tools/trophy_names.py tools/hang_report.py tools/crash_report.py tools/crash_upload.py tools/apply_update.py \
    tools/install_update.py tools/net_overlay.py tools/check_game_files.py \
    tools/game_files_102.json.gz "$stage/tools/"
# PkgTool (LibOrbisPkg, LGPL-3.0): Advanced -> Install game update unpacks the player's own update PKG.
mkdir -p "$stage/tools/pkgtool"
cp tools/pkgtool/PkgTool.exe tools/pkgtool/LibOrbisPkg.dll "$stage/tools/pkgtool/"
# Every launcher module and data file (0.6.1 shipped without net_lan.py, which the launcher
# imported at start: it did not open, GitHub #208).
cp launcher/*.py launcher/*.pyw launcher/*.json "$stage/launcher/"
# The package's version (tools/VERSION; the launcher's updates compare it with the releases).
cp tools/VERSION "$stage/VERSION"
# RecompLauncher's setup file, at the top of the release next to the launcher executable.
cp recomplauncher.json "$stage/recomplauncher.json"
cp launcher/assets/uncharted.ico launcher/assets/icon.png "$stage/launcher/assets/"
cp tools/README-Windows.txt "$stage/README.txt"
cp gow3_pc/LICENSE "$stage/LICENSE.txt"
cp tools/github/CHANGELOG.md "$stage/CHANGELOG.md"

# Licenses of the sources built into the runtime, and of every MSYS2 package whose DLL ships: its
# license files and, in THIRD-PARTY.txt, its version, license and source (some packages, FFmpeg
# among them, carry no license file).
licenses=$stage/licenses
mkdir -p "$licenses"
mkdir -p "$licenses/renodx"
cp gow3_pc/hdr/renodx/LICENSE gow3_pc/hdr/renodx/SOURCE.txt "$licenses/renodx/"
for dir in gow3_pc/gpu/third_party/* gow3_pc/third_party/*; do
    for file in "$dir"/LICENSE* "$dir"/COPYING* "$dir"/COPYRIGHT* "$dir"/NOTICE*; do
        [[ -f $file ]] || continue
        mkdir -p "$licenses/$(basename -- "$dir")"
        cp "$file" "$licenses/$(basename -- "$dir")/"
    done
done
# Built into the Recomp Achievements library.
for part in rcheevos cjson; do
    mkdir -p "$licenses/$part"
    cp "gow3_pc/third_party/RecompAchievements/sdk/third_party/$part/LICENSE" "$licenses/$part/"
done
head -n 24 gow3_pc/gpu/third_party/gcn/include/gcn/si_ci_vi_merged_offset.h > "$licenses/gcn-headers.txt"
mkdir -p "$licenses/liborbispkg"
cp tools/pkgtool/LICENSE.txt "$licenses/liborbispkg/LICENSE.txt"
echo "PkgTool and LibOrbisPkg 0.2.231 by Maxton, unchanged; source: https://github.com/maxton/LibOrbisPkg" \
    > "$licenses/liborbispkg/SOURCE.txt"
pacman=$(command -v pacman || echo "$msys/usr/bin/pacman")
# Three pacman calls in all (one per DLL took minutes on the CI runner).
dlls=()
for dll in "$stage"/gow3_pc/out/*.dll; do
    dlls+=("$(cygpath -m "$msys/clang64/bin/$(basename -- "$dll")")")
done
mapfile -t packages < <({ "$pacman" -Qqo "${dlls[@]}" 2>/dev/null || true; } | sort -u)
{ "$pacman" -Qlq "${packages[@]}" | grep '/share/licenses/.*[^/]$' || true; } | while read -r file; do
    name=${file#*/share/licenses/}
    mkdir -p "$licenses/msys2/$(dirname -- "$name")"
    cp "$msys$file" "$licenses/msys2/$name"
done
{
    echo "Third-party packages whose DLLs ship in gow3_pc\\out (MSYS2 CLANG64 builds)."
    echo "Their sources: https://repo.msys2.org/mingw/sources/ and https://packages.msys2.org/"
    "$pacman" -Qi "${packages[@]}" | awk '/^Name /{print ""} /^(Name|Version|Licenses|URL) /{print}'
} > "$licenses/THIRD-PARTY.txt"

# DLAA (tools/fetch_aa_files.sh), when fetched: our gow3_dlss.dll bridge (with NVIDIA's license).
# NVIDIA's vendor DLLs (nvngx_dlss.dll, nvngx_dlssg.dll) are NOT bundled: the launcher downloads
# and updates them with launcher/vendor_dlls.py. Without the bridge the DLSS choices are left out.
if [[ -f gow3_pc/out/gow3_dlss.dll ]]; then
    cp gow3_pc/out/gow3_dlss.dll "$stage/gow3_pc/out/"
    mkdir -p "$licenses/nvidia-dlss" "$licenses/gow3-dlss-bridge"
    dlss_license=${NVIDIA_DLSS_LICENSE:-}
    if [[ -z $dlss_license ]]; then
        for file in downloads/dlss-sdk-*/LICENSE.txt; do
            [[ -f $file ]] && { dlss_license=$file; break; }
        done
    fi
    [[ -f $dlss_license ]] || { echo 'Need the DLSS license (NVIDIA_DLSS_LICENSE).' >&2; exit 1; }
    cp "$dlss_license" "$licenses/nvidia-dlss/LICENSE.txt"
    cp gow3_pc/gpu/dlss_bridge/LICENSE.txt "$licenses/gow3-dlss-bridge/LICENSE.txt"
fi
if [[ -f gow3_pc/fsr4_shaders/fsr4_model_v07_i8_native_1080_pre.spv ]]; then
    mkdir -p "$stage/gow3_pc/fsr4_shaders" "$licenses/fsr4"
    cp gow3_pc/fsr4_shaders/LICENSE-FSR4-v07.txt gow3_pc/fsr4_shaders/*.spv gow3_pc/fsr4_shaders/*.bin \
        gow3_pc/fsr4_shaders/*.json "$stage/gow3_pc/fsr4_shaders/"
    cp gow3_pc/fsr4_shaders/LICENSE-FSR4-v07.txt "$licenses/fsr4/"
fi

# AMD FidelityFX SDK v2.4.0 official Vulkan providers: bundled (FSR is not a launcher download).
# They provide FSR 3.1.6 / 4.1.2 / 4.1.2 Lite upscaling and FSR Frame Generation 3.1.6 / 4.0.2.
for dll in amd_fidelityfx_upscaler_vk.dll amd_fidelityfx_framegeneration_vk.dll; do
    [[ -f gow3_pc/out/$dll ]] || {
        echo "Missing bundled AMD FSR runtime gow3_pc/out/$dll; run tools/fetch_aa_files.sh fsr4" >&2
        exit 1
    }
    cp "gow3_pc/out/$dll" "$stage/gow3_pc/out/"
done

# DittoSR (optional MIT FFX Vulkan upscaler, fetched by tools/fetch_aa_files.sh ditto):
# its DLL and license/notices travel beside the official runtime.
if [[ -f gow3_pc/out/dittosr_vk.dll ]]; then
    cp gow3_pc/out/dittosr_vk.dll "$stage/gow3_pc/out/"
    ditto_licenses=downloads/ditto-0.7.1/DittoSR
    [[ -f $ditto_licenses/LICENSE && -f $ditto_licenses/THIRD-PARTY-NOTICES.md ]] || {
        echo "Missing DittoSR license files in $ditto_licenses; run tools/fetch_aa_files.sh ditto" >&2
        exit 1
    }
    mkdir -p "$licenses/dittosr"
    cp "$ditto_licenses/LICENSE" "$ditto_licenses/THIRD-PARTY-NOTICES.md" "$licenses/dittosr/"
    cp -R "$ditto_licenses/licenses/." "$licenses/dittosr/"
fi

"$python_home/python.exe" tools/copy_python.py "$python_home" "$stage/python"
# Python's own license is python\LICENSE.txt; the licenses of the bundled site-packages
# (Pillow, privatebin and its runtime dependencies) go under licenses\python\<package>\.
shopt -s nullglob
for dist in "$python_home"/Lib/site-packages/*.dist-info; do
    base=${dist##*/}; base=${base%.dist-info}; name=${base%-*}; name=${name,,}
    case $name in
        pillow|privatebin|base58|certifi|cffi|cryptography|h11|httpcore|httpx|idna|msgspec|pycparser|anyio|typing_extensions) ;;
        *) continue ;;
    esac
    for file in "$dist"/licenses/* "$dist"/licenses/*/* "$dist"/LICENSE* "$dist"/COPYING* "$dist"/NOTICE* "$dist"/AUTHORS*; do
        [[ -f $file ]] || continue
        target="$licenses/python/$name"
        mkdir -p "$target"
        rel=${file#"$dist"/}
        rel=${rel#licenses/}
        mkdir -p "$target/$(dirname -- "$rel")"
        cp "$file" "$target/$rel"
    done
done
shopt -u nullglob

windres tools/windows_starter/starter.rc -O coff -o dist/stage/starter.res.o
clang -O2 -municode -mwindows tools/windows_starter/starter.c dist/stage/starter.res.o \
    -o "$stage/Uncharted Launcher.exe"

find "$stage" -name __pycache__ -prune -exec rm -rf {} +
# Vendor upscaler DLLs managed by the launcher (launcher/vendor_dlls.json) are not shipped.
# The bundled official AMD FidelityFX Vulkan providers are the only exception.
vendor_dlls=$(find "$stage/gow3_pc/out" -maxdepth 1 -type f \( -iname 'nvngx_dlss*.dll' -o -iname 'sl.*.dll' \
    -o -iname 'libxess*.dll' -o -iname 'libxell.dll' -o -iname 'amd_fidelityfx_*.dll' \) \
    ! -name 'amd_fidelityfx_upscaler_vk.dll' ! -name 'amd_fidelityfx_framegeneration_vk.dll' -print)
if [[ -n $vendor_dlls ]]; then
    echo "Package holds vendor upscaler DLLs that the launcher must download itself:" >&2
    echo "$vendor_dlls" >&2
    exit 1
fi
# Nothing from the game or a player (game executables, saves, shader caches, logs) may ship.
forbidden=$(find "$stage" \( -iname eboot.bin -o -iname '*.elf' -o -iname sce_sys -o -iname savedata \
    -o -iname cache -o -iname '*.log' -o -iname 'probe*.ini' -o -iname '*.pkg' -o -iname '*.psarc' \
    -o -iname '*.pak' -o -iname 'boot*.bin' \) -print)
if [[ -n $forbidden ]]; then
    echo "Package holds files that must not ship:" >&2
    echo "$forbidden" >&2
    exit 1
fi

# Zip the clean stage before touching the existing package folder (the player's files never enter
# the stage, so they cannot enter the archive).
rm -f -- "$archive"
"$python_home/python.exe" -m zipfile -c "$archive" "$stage"
# Move the player's analysis folder out of the package folder before replacing its program files;
# restore_user_data below (or cleanup, if anything fails) puts it back.
if [[ -d $package/analysis ]]; then
    mv -- "$package/analysis" "$user_stow"
    stowed=1
fi
rm -rf -- "$package"
mv -- "$stage" "$package"
restore_user_data
du -sh "$package" "$archive"
