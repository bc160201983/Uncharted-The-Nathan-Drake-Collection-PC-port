"""Display, scaling, sharpening and latency rules shared by the launcher and its tests.

The runtime persists the two pickers as the existing keys:

upscaler=off|taa|taau|fsr3|fsr4|fsr4lite|fsr4v07|dlss|xess|ditto
    fsr1=0|1

The Upscaling picker lists Off, FSR 1, the bundled official FSR 3.1.6 / 4.1.2 / 4.1.2 Lite,
the unofficial FSR 4.0 INT8 when its model assets are installed, DLSS and XeSS. The
Anti-aliasing picker is Off/TAA and is available only with Off/FSR 1: upscaler=taa is
TAA-only, fsr1=1 with upscaler=taa is FSR 1 + TAA. Temporal upscalers are TAA-equivalent
underneath, so they force TAA and FSR 1 off and leave Anti-aliasing disabled at Off.

DLSS 4.5 is identified by nvngx_dlss.dll's Win32 file version 310.x (the official
DLSS SDK 310.9.16 DLL reports 310.9.16.0). While DLSS 4.5 is the selected upscaler,
anti-aliasing sharpness and RCAS are effectively off/0 for that frame; the stored
preferences are preserved for other upscalers.
"""

import ctypes
import re
import sys
from pathlib import Path

try:  # imported from launcher/ or with launcher/ on sys.path
    import vendor_dlls as dlls
except ImportError:  # pragma: no cover - only when imported outside the launcher tree
    dlls = None


TEMPORAL_UPSCALERS = ("taau", "fsr3", "fsr4", "fsr4lite", "fsr4v07", "dlss", "xess", "ditto")

# NVIDIA DLSS driver render-preset hints (NVSDK_NGX_DLSS_Hint_Render_Preset), grouped and
# labelled by model family: second-generation Transformer (L/M, DLSS 4.5), first-generation
# Transformer (J/K, DLSS 4), and legacy CNN (E/F, deprecated in the 310.x SDK). "default"
# follows the driver profile.
DLSS_PRESET_OPTIONS = (
    ("default", "Default"),
    ("l", "Transformer 2nd Gen (L)"),
    ("m", "Transformer 2nd Gen (M)"),
    ("j", "Transformer (J)"),
    ("k", "Transformer (K)"),
    ("e", "CNN (E, legacy)"),
    ("f", "CNN (F, legacy)"),
)
_DLSS_PRESETS = {value for value, _ in DLSS_PRESET_OPTIONS}


def normalize_dlss_preset(ini):
    """Unknown DLSS preset hints fall back to the driver default."""
    value = str(ini.get("dlss_preset", "default") or "default").strip().lower()
    if value not in _DLSS_PRESETS:
        return {"dlss_preset": "default"}
    return {} if value == ini.get("dlss_preset") else {"dlss_preset": value}

UPSCALING_LABELS = (
    ("off", "Off"),
    ("fsr1", "FSR 1"),
    ("taau", "TAAU"),
    ("fsr3", "FSR 3.1.6"),
    ("fsr4", "FSR 4.1.2"),
    ("fsr4lite", "FSR 4.1.2 Lite"),
    ("fsr4v07", "FSR 4.0 INT8 (unofficial)"),
    ("dlss", "DLSS"),
    ("xess", "XeSS"),
    ("ditto", "DittoSR 0.7.1"),
)
ANTI_ALIASING_LABELS = (("off", "Off"), ("taa", "TAA"))
UPSCALING_ACTIVE = ("fsr1",) + TEMPORAL_UPSCALERS
# Runtime probe.ini `preset` values for the launcher Quality preset picker
# (gow3_settings.cpp Preset: NativeAA=0, Quality=1, Balanced=2, Performance=3, UltraPerformance=4).
UPSCALE_PRESET_VALUES = {"off": "0", "quality": "1", "balanced": "2", "performance": "3", "ultra": "4"}


def windows_hdr_available():
    """Whether Windows reports HDR / advanced color enabled on an active display.

    Returns True when an active display reports advanced color supported and enabled
    (Windows HDR on), False when active displays are found but none has it enabled,
    and None when the Windows display configuration cannot be queried (non-Windows,
    Wine, or an API failure), so callers leave the HDR setting untouched.
    """
    if sys.platform != "win32":
        return None
    try:
        class Luid(ctypes.Structure):
            _fields_ = [("LowPart", ctypes.c_uint32), ("HighPart", ctypes.c_int32)]

        class Rational(ctypes.Structure):
            _fields_ = [("Numerator", ctypes.c_uint32), ("Denominator", ctypes.c_uint32)]

        class SourceInfo(ctypes.Structure):
            _fields_ = [("adapterId", Luid), ("id", ctypes.c_uint32),
                        ("modeInfoIdx", ctypes.c_uint32), ("statusFlags", ctypes.c_uint32)]

        class TargetInfo(ctypes.Structure):
            _fields_ = [("adapterId", Luid), ("id", ctypes.c_uint32),
                        ("modeInfoIdx", ctypes.c_uint32), ("outputTechnology", ctypes.c_uint32),
                        ("rotation", ctypes.c_uint32), ("scaling", ctypes.c_uint32),
                        ("refreshRate", Rational), ("scanLineOrdering", ctypes.c_uint32),
                        ("targetAvailable", ctypes.c_int32), ("statusFlags", ctypes.c_uint32)]

        class PathInfo(ctypes.Structure):
            _fields_ = [("sourceInfo", SourceInfo), ("targetInfo", TargetInfo),
                        ("flags", ctypes.c_uint32)]

        class DeviceInfoHeader(ctypes.Structure):
            _fields_ = [("type", ctypes.c_uint32), ("size", ctypes.c_uint32),
                        ("adapterId", Luid), ("id", ctypes.c_uint32)]

        class AdvancedColorInfo(ctypes.Structure):
            _fields_ = [("header", DeviceInfoHeader), ("value", ctypes.c_uint32),
                        ("colorEncoding", ctypes.c_uint32),
                        ("bitsPerColorChannel", ctypes.c_uint32)]

        user32 = ctypes.WinDLL("user32", use_last_error=True)
        user32.GetDisplayConfigBufferSizes.argtypes = [
            ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32)]
        user32.GetDisplayConfigBufferSizes.restype = ctypes.c_int32
        user32.QueryDisplayConfig.argtypes = [
            ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(PathInfo),
            ctypes.POINTER(ctypes.c_uint32), ctypes.c_void_p, ctypes.c_void_p]
        user32.QueryDisplayConfig.restype = ctypes.c_int32
        user32.DisplayConfigGetDeviceInfo.argtypes = [ctypes.POINTER(AdvancedColorInfo)]
        user32.DisplayConfigGetDeviceInfo.restype = ctypes.c_int32
        path_count = ctypes.c_uint32(0)
        mode_count = ctypes.c_uint32(0)
        # QDC_ONLY_ACTIVE_PATHS = 2.
        if user32.GetDisplayConfigBufferSizes(2, ctypes.byref(path_count),
                                              ctypes.byref(mode_count)) != 0:
            return None
        if path_count.value == 0:
            return None
        paths = (PathInfo * path_count.value)()
        modes = ctypes.create_string_buffer(max(1, mode_count.value) * 256)
        count = ctypes.c_uint32(path_count.value)
        if user32.QueryDisplayConfig(2, ctypes.byref(count), paths, ctypes.byref(mode_count),
                                     modes, None) != 0:
            return None
        queried = False
        for i in range(count.value):
            target = paths[i].targetInfo
            info = AdvancedColorInfo()
            info.header.type = 9  # DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO
            info.header.size = ctypes.sizeof(AdvancedColorInfo)
            info.header.adapterId = target.adapterId
            info.header.id = target.id
            if user32.DisplayConfigGetDeviceInfo(ctypes.byref(info)) == 0:
                queried = True
                if info.value & 1 and info.value & 2:  # supported and enabled
                    return True
        return False if queried else None
    except Exception:
        return None


def unified_choice(ini):
    """The Upscaling picker value for an ini mapping."""
    upscaler = str(ini.get("upscaler", "off") or "off").strip().lower()
    if upscaler == "fsr411":  # removed FSR 4.1.1 replay: AMD's official latest FSR 4
        upscaler = "fsr4"
    fsr1 = str(ini.get("fsr1", "0") or "0").strip() == "1"
    if upscaler in TEMPORAL_UPSCALERS:
        return upscaler
    if fsr1:
        return "fsr1"
    return "off"


def anti_aliasing_choice(ini):
    """The Anti-aliasing picker: TAA only with Off/FSR 1; temporal upscalers force Off."""
    upscaler = str(ini.get("upscaler", "off") or "off").strip().lower()
    return "taa" if upscaler == "taa" else "off"


def anti_aliasing_locked(ini):
    """True when a temporal upscaler has taken over AA (Anti-aliasing shows Off, disabled)."""
    return unified_choice(ini) in TEMPORAL_UPSCALERS


def choice_updates(choice, taa=None):
    """Ini keys written by choosing one value in the unified Upscaling picker.

    `taa` is the current Anti-aliasing=TAA state when the new choice is Off/FSR 1;
    temporal upscalers always force TAA and FSR 1 off.
    """
    keep_taa = False if taa is None else bool(taa)
    if choice == "off":
        return {"upscaler": "taa" if keep_taa else "off", "fsr1": "0"}
    if choice == "fsr1":
        return {"upscaler": "taa" if keep_taa else "off", "fsr1": "1"}
    if choice in TEMPORAL_UPSCALERS:
        return {"upscaler": choice, "fsr1": "0"}
    return {"upscaler": "off", "fsr1": "0"}


def anti_aliasing_updates(ini, choice):
    """Ini keys written by the Anti-aliasing Off/TAA picker (no-op with a temporal upscaler)."""
    if anti_aliasing_locked(ini):
        return {}
    return {"upscaler": "taa" if choice == "taa" else "off"}


def normalize_upscaling(ini):
    """Legacy cleanup: temporal upscalers are TAA-equivalent and never combine with FSR 1/TAA.

    Returns the ini keys to rewrite (empty when the file is already consistent).
    """
    upscaler = str(ini.get("upscaler", "off") or "off").strip().lower()
    fixes = {}
    if upscaler == "fsr411":
        fixes["upscaler"] = "fsr4"
        upscaler = "fsr4"
    if upscaler in TEMPORAL_UPSCALERS and str(ini.get("fsr1", "0") or "0").strip() == "1":
        fixes["fsr1"] = "0"
    return fixes


def upscaling_active(choice):
    """True when the choice actually scales/anti-aliases (Off and TAA-only are native)."""
    return choice in UPSCALING_ACTIVE


def upscale_preset_value(choice):
    """The runtime `preset` ini value for the launcher's Quality preset choice."""
    return UPSCALE_PRESET_VALUES.get(str(choice or "off").strip().lower(), "0")


def upscale_from_preset(value):
    """The launcher Quality preset choice for a runtime `preset` ini value, or None."""
    text = str(value if value is not None else "").strip()
    for choice, preset in UPSCALE_PRESET_VALUES.items():
        if preset == text:
            return choice
    return None


def upscaling_temporal(choice):
    return choice in TEMPORAL_UPSCALERS


def fsr1_only(choice):
    """FSR 1 without a temporal upscaler: no Native AA quality preset."""
    return choice == "fsr1"


def _fsr4_assets(root):
    """The unofficial FSR 4.0 INT8 model assets (v07 files)."""
    return (Path(root) / "gow3_pc/fsr4_shaders/fsr4_model_v07_i8_native_1080_pre.spv").is_file()


def _fsr_official(root):
    """AMD's bundled official FidelityFX SDK signed Vulkan upscaler provider."""
    return (Path(root) / "gow3_pc/out/amd_fidelityfx_upscaler_vk.dll").is_file()


def _dlss_bridge(root):
    return (Path(root) / "gow3_pc/out/gow3_dlss.dll").is_file()


def _ditto_dll(root):
    """The MIT-licensed DittoSR FFX Vulkan provider shipped beside the runtime."""
    return (Path(root) / "gow3_pc/out/dittosr_vk.dll").is_file()


def fsr4_official_capable_gpu(gpu_name):
    """GPUs AMD's official FSR 4.1.2 provider advertises a full model for: Radeon RX
    6000/7000/9000, Radeon 8000S (Ryzen AI Max) and Radeon 880M/890M (Ryzen AI 9/Z2).
    Other INT8-capable hardware (e.g. Radeon 860M, RTX) falls back to FSR 4.1.2 Lite."""
    n = " ".join(str(gpu_name or "").lower().replace("(tm)", " ").replace("(r)", " ").split())
    if re.search(r"\brx\s*(?:6\d{3}|7\d{3}|9\d{3})\b", n):
        return True
    return bool(re.search(r"\bradeon\s*(?:80[4-6]0s|8[89]0m)\b", n))


def fsr4_lite_capable_gpu(gpu_name):
    """Conservative name-based check for hardware that can run bundled FSR 4.1.2 Lite."""
    n = " ".join(str(gpu_name or "").lower().replace("(tm)", " ").replace("(r)", " ").split())
    if re.search(r"\brtx\b", n):
        return True
    if re.search(r"\brx\s*(?:6\d{3}|7\d{3}|9\d{3})\b", n):
        return True
    return bool(re.search(r"\bradeon\s*(?:6[6-9][0-9]m|7[0-9]{2}m|8[0-9]{2}m|80[4-6]0s)\b", n))


def dlss_capable_gpu(gpu_name):
    """NVIDIA RTX (Turing and newer) for DLSS Super Resolution."""
    n = " ".join(str(gpu_name or "").lower().split())
    return bool(re.search(r"\brtx\b", n))


def dlss_frame_gen_capable_gpu(gpu_name):
    """NVIDIA RTX 40/50 for DLSS Frame Generation."""
    n = " ".join(str(gpu_name or "").lower().split())
    return bool(re.search(r"\brtx\s*(?:40|50)\d{2}\b", n))


def fsr4_frame_gen_capable_gpu(gpu_name):
    """AMD's ML FSR Frame Generation 4.0.2 is offered for Radeon RX 9000."""
    n = " ".join(str(gpu_name or "").lower().split())
    return bool(re.search(r"\brx\s*9\d{3}\b", n))


def upscaling_options(root, gpu_name=None):
    """Available unified Upscaling choices for the runtime installed under root.
    gpu_name=None keeps every installed file-based choice (used by display unit tests);
    a GPU name hides providers that GPU cannot run."""
    def capable(check):
        return gpu_name is None or check(gpu_name)

    options = [entry for entry in UPSCALING_LABELS[:4]]  # Off, FSR 1, TAAU, FSR 3.1.6
    if _fsr4_assets(root) and capable(fsr4_lite_capable_gpu):
        options.append(("fsr4v07", "FSR 4.0 INT8 (unofficial)"))
    if _fsr_official(root):
        if capable(fsr4_official_capable_gpu):
            options.append(("fsr4", "FSR 4.1.2"))
        if capable(fsr4_lite_capable_gpu):
            options.append(("fsr4lite", "FSR 4.1.2 Lite"))
    if _dlss_bridge(root) and capable(dlss_capable_gpu):
        options.append(("dlss", dlss_label(root)))
    # XeSS is offered before the optional runtime is installed: without the downloaded
    # libxess.dll the runtime reports why and falls back to FSR 3.1.
    options.append(("xess", xess_label(root)))
    if _ditto_dll(root):
        options.append(("ditto", "DittoSR 0.7.1"))
    return options


FSR_CHOICES = ("fsr3", "fsr4", "fsr4lite", "fsr4v07")
FSR_VERSION_CHOICES = ("fsr1",) + FSR_CHOICES


def upscaling_family(choice):
    """The launcher's provider family for a persisted unified upscaler choice."""
    return "fsr" if choice in FSR_VERSION_CHOICES else choice


def upscaling_family_options(options):
    """The regular provider picker beside the version/preset control: Off, FSR,
    DLSS and XeSS (only families that have at least one available choice)."""
    values = {value for value, _ in options}
    families = [("off", "Off")]
    if "taau" in values:
        families.append(("taau", "TAAU"))
    if any(value in values for value in FSR_VERSION_CHOICES):
        families.append(("fsr", "FSR"))
    if "dlss" in values:
        families.append(("dlss", "DLSS"))
    if "xess" in values:
        families.append(("xess", "XeSS"))
    if "ditto" in values:
        families.append(("ditto", "DittoSR"))
    return families


def preferred_fsr_choice(choices):
    """Default FSR version when choosing the FSR family: official 4.1.2, then Lite, then
    3.1.6, then the unofficial FSR 4.0 INT8 model."""
    available = set(choices)
    for choice in ("fsr4", "fsr4lite", "fsr3", "fsr4v07"):
        if choice in available:
            return choice
    return None


def frame_gen_options(gpu_name=None):
    """Available Frame Generation providers for the GPU. gpu_name=None (before GPU detection)
    keeps the complete file-independent list; a detected name hides unsupported vendors."""
    options = [("0", "Off")]
    if gpu_name is None or dlss_frame_gen_capable_gpu(gpu_name):
        options.append(("1", "NVIDIA DLSS"))
    options.append(("2", "AMD FSR 3.1.6"))
    if gpu_name is None or fsr4_frame_gen_capable_gpu(gpu_name):
        options.append(("4", "AMD FSR 4.0.2"))
    return options


def is_dlss45(version):
    """True for the DLSS 4.5 family (nvngx_dlss.dll file version 310.x)."""
    if not version:
        return False
    try:
        major = int(version[0])
    except (TypeError, ValueError, IndexError):
        return False
    return major == 310


def installed_dlss_path(root):
    return Path(root) / "gow3_pc/out/nvngx_dlss.dll"


def installed_dlss_version(root, read_version=None):
    """Win32 file version of the runtime's nvngx_dlss.dll, or None."""
    path = installed_dlss_path(root)
    if not path.is_file():
        return None
    reader = read_version or (dlls.read_file_version if dlls is not None else None)
    if reader is None:
        return None
    try:
        return reader(path)
    except OSError:
        return None


def dlss_label(root):
    """Dynamic upscaler label from the installed NVIDIA runtime."""
    version = installed_dlss_version(root)
    if not version:
        return "DLSS"
    text = dlls.version_text(version) if dlls is not None else ".".join(map(str, version))
    return f"DLSS 4.5 ({text})" if is_dlss45(version) else f"DLSS {text}"


def xess_runtime_version(root):
    """Installed XeSS SDK release (or the DLL's file version as a fallback), or None.

    Intel's SDK 3.0.2 archive labels its libxess.dll 2.0.2.68 (the API/file version lags the
    SDK release), so the launcher's recorded release version wins while the DLL still matches
    the installed file checksum.
    """
    path = Path(root) / "gow3_pc/out/libxess.dll"
    if not path.is_file():
        return None
    if dlls is not None:
        release = dlls.installed_release_version(root, "intel_xess", "libxess.dll")
        if release:
            return dlls.version_text(release)
        try:
            version = dlls.read_file_version(path)
        except OSError:
            version = None
        if version:
            return dlls.version_text(version)
    return None


def xess_label(root):
    """Dynamic XeSS upscaler label from the downloaded runtime's version."""
    version = xess_runtime_version(root)
    return f"XeSS {version}" if version else "XeSS"


def aa_sharpen_effective(sharpen, sharpness, upscaling, dlss45):
    """Effective (enabled, strength) of the anti-aliasing sharpening controls.

    DLSS 4.5 gets 0: its model is already sharp, so extra AA sharpening is disabled and
    shown as 0% while stored user values remain for other upscalers.
    """
    try:
        strength = float(sharpness)
    except (TypeError, ValueError):
        strength = 0.0
    strength = max(0.0, min(strength, 2.0))
    supported = upscaling in TEMPORAL_UPSCALERS
    enabled = bool(sharpen) and supported and not (upscaling == "dlss" and dlss45)
    return enabled, (strength if enabled else 0.0)


def rcas_effective(rcas, rcas_strength, upscaling, dlss45):
    """Effective (enabled, strength) for RCAS; off/0 while DLSS 4.5 is selected."""
    try:
        strength = int(float(rcas_strength))
    except (TypeError, ValueError):
        strength = 75
    strength = max(0, min(strength, 100))
    enabled = bool(rcas) and not (upscaling == "dlss" and dlss45)
    return enabled, (strength if enabled else 0)


# Single dynamic latency row: the vendor API decides the label and the setting it writes.
LATENCY_VENDORS = {
    "nvidia": {
        "key": "reflex",
        "label": "NVIDIA Reflex",
        "hint": "NVIDIA Reflex low-latency sleep before input sampling (VK_NV_low_latency2). "
                "Works with or without Frame Generation.",
    },
    "amd": {
        "key": "anti_lag",
        "label": "AMD Anti-Lag",
        "hint": "AMD Anti-Lag (VK_AMD_anti_lag): software pacing and input-stage timing on "
                "drivers that offer the extension and feature.",
    },
}


def gpu_vendor(name):
    """'nvidia', 'amd', 'intel' or None from a graphics card's name."""
    if not name:
        return None
    text = str(name).lower()
    if any(token in text for token in ("nvidia", "geforce", "rtx", "gtx", "quadro", "tesla")):
        return "nvidia"
    if any(token in text for token in ("amd", "radeon", "fidelityfx")):
        return "amd"
    if any(token in text for token in ("intel", "iris", "uhd graphics", "hd graphics", "arc a", "arc b", "arc pro")):
        return "intel"
    return None


def latency_choice(gpu_name, supported_keys=("reflex", "anti_lag")):
    """The single latency row for a GPU, or None when its vendor API is not offered yet."""
    vendor = gpu_vendor(gpu_name)
    info = LATENCY_VENDORS.get(vendor)
    if info is None or info["key"] not in supported_keys:
        return None
    return {"vendor": vendor, **info}


# Frame Generation providers persisted as frame_gen=0|1|2|4: Off, NVIDIA DLSS, AMD FSR 3.1.6,
# AMD FSR 4.0.2. Legacy XeSS Frame Generation configs (3, xess, xefg) and other invalid
# values become Off; XeSS Frame Generation was never available on Vulkan.
FRAME_GEN_CHOICES = ("0", "1", "2", "4")
_FRAME_GEN_VALUES = {
    "0": "0", "off": "0",
    "1": "1", "dlss": "1",
    "2": "2", "fsr3": "2",
    "4": "4", "fsr4": "4",
}


def frame_gen_choice(ini):
    """The Frame Generation picker value: 0 Off, 1 DLSS, 2 FSR 3.1.6, 4 FSR 4.0.2."""
    value = str(ini.get("frame_gen", "0") or "0").strip().lower()
    return _FRAME_GEN_VALUES.get(value, "0")


def normalize_frame_generation(ini):
    """Legacy cleanup: removed/unavailable Frame Generation values become Off."""
    value = str(ini.get("frame_gen", "0")).strip().lower()
    choice = _FRAME_GEN_VALUES.get(value)
    if choice is None:
        return {"frame_gen": "0"}
    return {} if value == choice else {"frame_gen": choice}


def frame_gen_selected(ini):
    """True while a Frame Generation provider (DLSS or AMD FSR) is selected."""
    return frame_gen_choice(ini) != "0"


def reflex_locked(ini):
    """Reflex is forced on and its control disabled while Frame Generation is selected."""
    return frame_gen_selected(ini)


# VRR optimization (Special K formula, displays up to 120 Hz). Mirrors gow3_vrr.h; the runtime
# is authoritative, these helpers drive the launcher's explanation and tests.
VRR_MAX_REFRESH_HZ = 120.0


def vrr_optimal_fps(refresh_hz):
    """Special K's VRR-friendly frame rate ceiling: R - R^2/3600, minus 0.5% + 0.0015 FPS.

    Only displays at or below 120 Hz get a derived cap; above that the user's lock is kept.
    """
    refresh_hz = float(refresh_hz or 0.0)
    if refresh_hz <= 0.0 or refresh_hz > VRR_MAX_REFRESH_HZ:
        return 0.0
    fps = refresh_hz - (refresh_hz * refresh_hz) / 3600.0
    fps -= 0.005 * fps + 0.0015
    return fps if fps > 0.0 else 0.0


def vrr_effective_limit(fps_limit, refresh_hz, enabled=True):
    """(effective FPS, vrr_capped): lower of the user's lock and the VRR optimum.

    fps_limit 0 means uncapped. A lower explicit lock is kept unchanged; only a higher or
    uncapped limit is lowered to the VRR optimum. Returns (user limit as float, False) when
    VRR is off or no cap applies.
    """
    user = int(fps_limit or 0)
    optimum = vrr_optimal_fps(refresh_hz) if enabled else 0.0
    if optimum > 0.0 and (user <= 0 or user > optimum):
        return optimum, True
    return float(user), False


def vrr_effective_vsync(vsync, vrr):
    """VRR locks VSync on; turning VRR off restores the user's stored VSync value."""
    return bool(vsync or vrr)


def _amd_vrr_range(payload):
    """Validated AMD FreeSync / Adaptive-Sync VSDB VRR range (Linux drm_edid.c rules)."""
    if len(payload) < 8:
        return (0, 0)
    version = payload[3]
    if version < 1:
        return (0, 0)
    minimum = {1: 8, 2: 13, 3: 15}.get(version, 15)
    if len(payload) < minimum:
        return (0, 0)
    if not (payload[4] & 0x01):  # FreeSync/Adaptive-Sync support bit
        return (0, 0)
    lo, hi = payload[5], payload[6]
    if version >= 3 and len(payload) >= 15:
        extended = payload[13] | ((payload[14] & 0x03) << 8)
        if len(payload) >= 21:
            extended |= (payload[20] & 0x03) << 10
        if extended:
            hi = extended
    return (lo, hi) if 0 < lo < hi else (0, 0)


def _hf_vrr_range(payload):
    """Validated HDMI Forum VRR range from HF-VSDB or HF-SCDB payload bytes."""
    # Both blocks place the SCDS version at payload[3] (HF-VSDB after its OUI;
    # HF-SCDB after extended tag + 2 reserved bytes) and VRR fields at payload[8]/[9].
    if len(payload) < 10 or payload[3] != 1:
        return (0, 0)
    lo = payload[8] & 0x3F
    hi = ((payload[8] & 0xC0) << 2) | payload[9]
    return (lo, hi) if 0 < lo < hi else (0, 0)


def parse_edid_vrr(edid):
    """Return (min_hz, max_hz) from CTA AMD FreeSync/HDMI Forum VRR blocks, else (0, 0).

    Mirrors Gow3Vrr::ParseEdidVrr in gow3_pc/gpu/shim/gow3_vrr.h. A fixed-refresh display has
    no such block, so VRR optimization must stay unavailable rather than offering a placebo.
    """
    if not isinstance(edid, (bytes, bytearray)) or len(edid) < 128:
        return (0, 0)
    if bytes(edid[:8]) != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        return (0, 0)
    for block in range(1, min(edid[126], 32) + 1):
        start = block * 128
        if start + 128 > len(edid):
            break
        ext = edid[start:start + 128]
        if ext[0] != 0x02 or ext[1] < 3:
            continue
        dtd = 127 if ext[2] in (0,) or ext[2] > 127 else ext[2]
        p = 4
        while p + 1 <= dtd:
            header = ext[p]
            size = header & 0x1F
            if p + 1 + size > 128:
                break
            payload = ext[p + 1:p + 1 + size]
            tag = header >> 5
            if tag == 3 and size >= 3:
                oui = payload[0] | (payload[1] << 8) | (payload[2] << 16)
                if oui == 0x00001A:
                    lo, hi = _amd_vrr_range(payload)
                elif oui == 0xC45DD8:
                    lo, hi = _hf_vrr_range(payload)
                else:
                    lo, hi = 0, 0
                if 0 < lo < hi:
                    return (lo, hi)
            elif tag == 7 and size >= 10 and payload[0] == 0x79:
                lo, hi = _hf_vrr_range(payload)
                if 0 < lo < hi:
                    return (lo, hi)
            p += size + 1
    return (0, 0)

_VRR_DISPLAY_CACHE = {}


def parse_vrr_opt_in(value):
    """Windows Graphics > Advanced graphics settings > Variable refresh rate writes
    DirectXUserGlobalSettings = "VRROptimizeEnable=1;..." for this user. Only an explicit
    enable counts: a missing value is treated as unavailable (fail closed)."""
    if not isinstance(value, str):
        return False
    for part in value.split(";"):
        key, sep, val = part.partition("=")
        if sep and key.strip().lower() == "vrroptimizeenable":
            return val.strip() == "1"
    return False


def vrr_override_enabled(ini):
    """Whether the player explicitly forced VRR optimization without a detected display."""
    value = (ini or {}).get("vrr_override", "0")
    if isinstance(value, str):
        return value.strip().lower() in ("1", "true", "yes", "on")
    return bool(value)


def vrr_available(ini):
    """VRR can be enabled when the EDID advertises it or the player forces it on (#461)."""
    return vrr_display_supported() or vrr_override_enabled(ini)


def vrr_display_supported():
    """Whether an active monitor EDID advertises FreeSync/Adaptive-Sync or HDMI VRR.

    Windows' own Graphics > Variable refresh rate opt-in is deliberately not required: it is
    off on many G-Sync/FreeSync systems (LG OLEDs, NVIDIA G-Sync) while VRR itself works, and
    requiring it hid the VRR option (#461). The launcher's Force VRR optimization toggle is the
    explicit fallback when even the EDID cannot be read reliably.
    """
    if "value" in _VRR_DISPLAY_CACHE:
        return _VRR_DISPLAY_CACHE["value"]
    supported = False
    try:
        import winreg
    except ImportError:
        _VRR_DISPLAY_CACHE["value"] = False
        return False
    try:
        root = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                              r"SYSTEM\CurrentControlSet\Enum\DISPLAY")
        try:
            index = 0
            while not supported:
                try:
                    cls = winreg.EnumKey(root, index)
                except OSError:
                    break
                index += 1
                try:
                    class_key = winreg.OpenKey(root, cls)
                except OSError:
                    continue
                try:
                    sub = 0
                    while not supported:
                        try:
                            instance = winreg.EnumKey(class_key, sub)
                        except OSError:
                            break
                        sub += 1
                        try:
                            params = winreg.OpenKey(class_key, instance + r"\Device Parameters")
                        except OSError:
                            continue
                        try:
                            edid, _kind = winreg.QueryValueEx(params, "EDID")
                        except OSError:
                            continue
                        finally:
                            winreg.CloseKey(params)
                        lo, hi = parse_edid_vrr(edid)
                        if lo and hi:
                            supported = True
                finally:
                    winreg.CloseKey(class_key)
        finally:
            winreg.CloseKey(root)
    except (ImportError, OSError, AttributeError):
        supported = False
    _VRR_DISPLAY_CACHE["value"] = supported
    return supported
