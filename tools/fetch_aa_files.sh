#!/usr/bin/env bash
# The files for NVIDIA DLAA and AMD FSR 4 Native AA (in-game menu -> Image -> Anti-aliasing), which
# are not part of this repository:
#   - NVIDIA DLSS SDK v310.9.16 (github.com/NVIDIA/DLSS, NVIDIA's license: LICENSE.txt): headers,
#     nvsdk_ngx_s.lib, nvngx_dlss.dll and nvngx_dlssg.dll (Frame Generation) into
#     downloads/dlss-sdk-<version>; with MSVC (Visual
#     Studio 2022 or its Build Tools) builds gow3_pc/gpu/dlss_bridge -> gow3_dlss.dll and puts
#     the bridge plus nvngx_dlss.dll/nvngx_dlssg.dll in gow3_pc/out for local testing. The
#     packaged launcher ships only gow3_dlss.dll: it downloads the vendor DLLs itself
#     (launcher/vendor_dlls.json). About 63 MB.
#   - FSR 4 v07 INT8 native model (AMD's MIT-licensed FidelityFX SDK source, built by Q2RTX:
#     github.com/FireBurn/Q2RTX) into gow3_pc/fsr4_shaders, the 1080 and 2160 tiers. About 6 MB.
#     It also fetches AMD's official FidelityFX SDK v2.4.0 signed Vulkan effect DLLs
#     (amd_fidelityfx_upscaler_vk.dll and amd_fidelityfx_framegeneration_vk.dll) into
#     gow3_pc/out: these provide official FSR 3.1.6 / 4.1.2 / 4.1.2 Lite and Frame Generation
#     3.1.6 / 4.0.2. They are bundled in the Windows package and SHA-256 verified. About 73 MB.
#   - Intel XeSS Super Resolution runtime (github.com/intel/xess releases, Intel's XeSS SDK; the
#     port bundles no Intel runtime or model): picks one official SDK version (XESS_VERSION,
#     default 3.0.2; 2.0.1/2.1.0/2.1.1/3.0.0/3.0.1/3.0.2 known, SHA-256 verified) and installs its
#     libxess.dll as gow3_pc/out/libxess-<version>.dll (selectable with GOW3_XESS_DLL).
#     If no default gow3_pc/out/libxess.dll exists it is installed as the default too.
# Usage: tools/fetch_aa_files.sh [dlss] [fsr4] [fsrvk] [xess] [ditto] (default dlss fsr4).
#        fsr4 (also fsrvk) includes AMD's official FidelityFX SDK signed Vulkan DLLs.
#        XESS_VERSION=2.1.1 tools/fetch_aa_files.sh xess
# Files already there are kept.
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
want=${*:-dlss fsr4}

fetch() {  # fetch URL FILE: downloads once, through a .part file
    [[ -s $2 ]] && return 0
    mkdir -p -- "$(dirname -- "$2")"
    curl -fsSL --retry 3 -o "$2.part" "$1"
    mv -- "$2.part" "$2"
}

if [[ $want == *dlss* ]]; then
    version=310.9.16
    sdk=downloads/dlss-sdk-$version
    base=https://raw.githubusercontent.com/NVIDIA/DLSS/v$version
    for header in nvsdk_ngx.h nvsdk_ngx_defs.h nvsdk_ngx_defs_dlssd.h nvsdk_ngx_defs_dlssg.h \
        nvsdk_ngx_defs_vk.h nvsdk_ngx_helpers.h nvsdk_ngx_helpers_cuda.h nvsdk_ngx_helpers_d3d.h \
        nvsdk_ngx_helpers_dlssd.h nvsdk_ngx_helpers_dlssd_cuda.h nvsdk_ngx_helpers_dlssd_d3d.h \
        nvsdk_ngx_helpers_dlssd_vk.h nvsdk_ngx_helpers_dlssg.h nvsdk_ngx_helpers_dlssg_d3d.h \
        nvsdk_ngx_helpers_dlssg_vk.h nvsdk_ngx_helpers_vk.h nvsdk_ngx_loader.h nvsdk_ngx_params.h \
        nvsdk_ngx_params_dlssd.h nvsdk_ngx_params_dlssg.h nvsdk_ngx_standalone_common.h \
        nvsdk_ngx_standalone_cuda.h nvsdk_ngx_vk.h; do
        fetch "$base/include/$header" "$sdk/include/$header"
    done
    for file in LICENSE.txt lib/Windows_x86_64/x64/nvsdk_ngx_s.lib \
        lib/Windows_x86_64/rel/nvngx_dlss.dll lib/Windows_x86_64/rel/nvngx_dlssg.dll; do
        fetch "$base/$file" "$sdk/$file"
    done
    # The bridge: MSVC through CMake's Visual Studio generator. Vulkan headers from the MSYS2
    # CLANG64 tree, copied alone (its C library headers must not reach MSVC).
    msys=${MSYS2_ROOT:-/c/msys64}
    msys=${msys%/}  # on GitHub's runner the MSYS2 root is "/": not "//clang64" (a network path)
    vulkan=downloads/vulkan-include
    mkdir -p "$vulkan"
    cp -r "$msys/clang64/include/vulkan" "$msys/clang64/include/vk_video" "$vulkan/"
    # Visual Studio (any edition with the C++ tools) through its own CMake; the generator follows
    # its version (17 = 2022, 18 = 2026: GitHub's windows-latest runners move between them).
    cmake_exe=$(command -v cmake.exe || true)
    generator="Visual Studio 17 2022"
    vswhere="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
    if [[ -x $vswhere ]]; then
        vs=$("$vswhere" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 \
             -property installationPath | tr -d '\r')
        major=$("$vswhere" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 \
                -property installationVersion | tr -d '\r' | cut -d. -f1)
        [[ $major == 18 ]] && generator="Visual Studio 18 2026"
        if [[ -n $vs && -x "$(cygpath -u "$vs")/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe" ]]; then
            cmake_exe="$(cygpath -u "$vs")/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
        fi
    fi
    [[ -n $cmake_exe && -x $cmake_exe ]] || { echo "No MSVC (Visual Studio Build Tools) found: DLSS bridge not built" >&2; exit 1; }
    root=$(cygpath -w "$PWD")
    "$cmake_exe" -S "$root\\gow3_pc\\gpu\\dlss_bridge" -B "$root\\gow3_pc\\out\\dlss-bridge" \
        -G "$generator" -A x64 -DDLSS_SDK_ROOT="$root\\downloads\\dlss-sdk-$version" \
        -DVULKAN_INCLUDE="$root\\downloads\\vulkan-include" > /dev/null
    "$cmake_exe" --build "$root\\gow3_pc\\out\\dlss-bridge" --config Release > /dev/null
    cp gow3_pc/out/dlss-bridge/Release/gow3_dlss.dll "$sdk/lib/Windows_x86_64/rel/nvngx_dlss.dll" \
        "$sdk/lib/Windows_x86_64/rel/nvngx_dlssg.dll" gow3_pc/out/
    echo "DLSS: gow3_pc/out/gow3_dlss.dll, nvngx_dlss.dll and nvngx_dlssg.dll ($version)"
fi

if [[ $want == *fsr4* ]]; then
    commit=ae8d628fae208813172446d1e49ed94150b04658
    base="https://raw.githubusercontent.com/FireBurn/Q2RTX/$commit/baseq2/fsr4_shaders"
    dest=gow3_pc/fsr4_shaders
    model=fsr4_model_v07_i8_native
    files=(LICENSE-FSR4-v07.txt rcas.spv fsr4_rcas.spv spd_auto_exposure.spv "${model}_pre.spv" "${model}_post.spv")
    # Native AA, and the upscaling models a render resolution below the output picks by its
    # scale (1.5 Quality, 1.7 Balanced, 2 Performance, more Ultra Performance): ~5 MB each.
    for preset in native quality balanced performance ultraperf; do
        model=fsr4_model_v07_i8_$preset
        files+=("${model}_initializers.bin" "${model}_pre_weights.bin" "${model}_shader_manifest.json")
        for tier in 1080 2160; do
            files+=("${model}_${tier}_pre.spv" "${model}_${tier}_post.spv")
            for pass in $(seq 1 12); do
                files+=("${model}_${tier}_pass${pass}.spv")
            done
        done
    done
    for file in "${files[@]}"; do
        fetch "$base/$file" "$dest/$file"
    done
    echo "FSR 4: ${#files[@]} files in $dest"
fi

if [[ $want == *xess* ]]; then
    version=${XESS_VERSION:-3.0.2}
    case $version in
        2.0.1)
            # No digest was published for this older tag in our checks.
            [[ ${XESS_ALLOW_UNVERIFIED:-0} == 1 ]] || {
                echo "XeSS: no pinned SHA-256 for SDK 2.0.1 (set XESS_ALLOW_UNVERIFIED=1 to accept the official archive)" >&2
                exit 1
            }
            want_sha= ;;
        2.1.0) want_sha=dbcd513934c8b9b4aa7ae6897c57ce16110ca4dcb229fe6f45a9b6d4dac18253 ;;
        2.1.1) want_sha=afbcd939160cbd7c5c6db4c4c6f79cab482492be23582b938f280d94561c9d40 ;;
        3.0.0) want_sha=0bc190710c64281c9d0a780e46c55da6f6237166eb165f24aa5bf00f90f98b42 ;;
        3.0.1) want_sha=b1a833677884b644a605276194c64706591dc2c41d66a2ff46808fedfab02df9 ;;
        3.0.2) want_sha=88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990 ;;
        *) echo "XeSS: no pinned SHA-256 for SDK $version (known: 2.0.1 2.1.0 2.1.1 3.0.0 3.0.1 3.0.2)" >&2
           exit 1 ;;
    esac
    url=https://github.com/intel/xess/releases/download/v$version/XeSS_SDK_$version.zip
    zip=downloads/xess-sdk-$version.zip
    if [[ ! -s $zip ]]; then
        mkdir -p downloads
        curl -fL --retry 3 -o "$zip.part" "$url"
        mv "$zip.part" "$zip"
    fi
    if [[ -n $want_sha ]]; then
        echo "$want_sha  $zip" | sha256sum -c - > /dev/null
    else
        echo "XeSS: SDK $version has no published digest to verify; using the downloaded archive" >&2
    fi
    member=$(unzip -Z1 "$zip" | grep -E '(^|/)libxess\.dll$' | head -n 1)
    [[ -n $member ]] || { echo "XeSS: libxess.dll is not in $zip" >&2; exit 1; }
    mkdir -p gow3_pc/out
    unzip -p "$zip" "$member" > "gow3_pc/out/libxess-$version.dll.part"
    mv "gow3_pc/out/libxess-$version.dll.part" "gow3_pc/out/libxess-$version.dll"
    if [[ ! -s gow3_pc/out/libxess.dll ]]; then
        cp "gow3_pc/out/libxess-$version.dll" gow3_pc/out/libxess.dll
    fi
    echo "XeSS: gow3_pc/out/libxess-$version.dll (SDK $version)"
fi

# Official AMD FidelityFX SDK v2.4.0 Vulkan effect providers, bundled with the package (FSR
# itself is not a launcher download: only NVIDIA DLSS and Intel XeSS runtimes are).
if [[ $want == *fsr4* || $want == *fsrvk* ]]; then
    sdk_version=2.4.0
    sdk_base="https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v$sdk_version/Kits/FidelityFX/signedbin"
    for spec in \
        "amd_fidelityfx_upscaler_vk.dll 4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7" \
        "amd_fidelityfx_framegeneration_vk.dll d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4"; do
        name=${spec%% *}
        sha=${spec##* }
        dest=gow3_pc/out/$name
        fetch "$sdk_base/$name" "$dest"
        echo "$sha  $dest" | sha256sum -c - > /dev/null || {
            echo "AMD FSR SDK: $dest failed its pinned SHA-256 check (SDK $sdk_version)" >&2
            exit 1
        }
    done
    echo "AMD FSR SDK: gow3_pc/out/amd_fidelityfx_{upscaler,framegeneration}_vk.dll ($sdk_version)"
fi

# DittoSR 0.7.1 (MIT, https://github.com/Vancete/DittoSR): a lightweight FFX API Vulkan
# upscaler, bundled as dittosr_vk.dll beside the official AMD provider. It is optional; the
# runtime simply leaves the DittoSR upscaler choice out when the DLL is absent.
if [[ $want == *ditto* ]]; then
    version=0.7.1
    zip=downloads/DittoSR-$version.zip
    fetch "https://github.com/Vancete/DittoSR/releases/download/v$version/DittoSR.zip" "$zip"
    echo "bcae6a9dfb095b5c3a081d7eed49c80cc336a80bcab0cc16aa1fa32f28b3cee2  $zip" | \
        sha256sum -c - > /dev/null || {
        echo "DittoSR: $zip failed its pinned SHA-256 check (release $version)" >&2
        exit 1
    }
    dir=downloads/ditto-$version
    mkdir -p "$dir" gow3_pc/out
    unzip -oq "$zip" 'DittoSR/build/amd_fidelityfx_vk.dll' 'DittoSR/LICENSE' \
        'DittoSR/THIRD-PARTY-NOTICES.md' 'DittoSR/licenses/*' -d "$dir"
    echo "9d422a80eac355e638ad35a0d8fd499b590d1bf05d6190ed8ffcfdfe415489a2  $dir/DittoSR/build/amd_fidelityfx_vk.dll" | \
        sha256sum -c - > /dev/null || {
        echo "DittoSR: extracted amd_fidelityfx_vk.dll failed its SHA-256 check" >&2
        exit 1
    }
    cp "$dir/DittoSR/build/amd_fidelityfx_vk.dll" gow3_pc/out/dittosr_vk.dll
    echo "DittoSR: gow3_pc/out/dittosr_vk.dll ($version)"
fi
