"""Display, scaling and sharpening rules shared by the launcher and its tests.

The runtime persists the two pickers as the existing keys:

    upscaler=off|taa|fsr3|fsr4|fsr411|dlss
    fsr1=0|1

The Upscaling picker only lists upscalers (Off, FSR 1, FSR 3.1, FSR 4, FSR 4.1.1,
DLSS). The Anti-aliasing picker is Off/TAA and is available only with Off/FSR 1:
upscaler=taa is TAA-only, fsr1=1 with upscaler=taa is FSR 1 + TAA. Temporal upscalers
(fsr3/fsr4/fsr411/dlss) are TAA-equivalent underneath, so they force TAA and FSR 1
off and leave Anti-aliasing disabled at Off.

DLSS 4.5 is identified by nvngx_dlss.dll's Win32 file version 310.x (the official
DLSS SDK 310.9.16 DLL reports 310.9.16.0). While DLSS 4.5 is the selected upscaler,
anti-aliasing sharpness and RCAS are effectively off/0 for that frame; the stored
preferences are preserved for other upscalers.
"""

import os
from pathlib import Path


TEMPORAL_UPSCALERS = ("fsr3", "fsr4", "fsr411", "dlss", "xess")

UPSCALING_LABELS = (
    ("off", "Off"),
    ("fsr1", "FSR 1"),
    ("fsr3", "FSR 3.1"),
    ("fsr4", "FSR 4"),
    ("fsr411", "FSR 4.1.1"),
    ("dlss", "DLSS"),
    ("xess", "XeSS"),
)
ANTI_ALIASING_LABELS = (("off", "Off"), ("taa", "TAA"))
UPSCALING_ACTIVE = ("fsr1",) + TEMPORAL_UPSCALERS
# Runtime probe.ini `preset` values for the launcher Quality preset picker
# (gow3_settings.cpp Preset: NativeAA=0, Quality=1, Balanced=2, Performance=3, UltraPerformance=4).
UPSCALE_PRESET_VALUES = {"off": "0", "quality": "1", "balanced": "2", "performance": "3", "ultra": "4"}


def unified_choice(ini):
    """The Upscaling picker value for an ini mapping."""
    upscaler = str(ini.get("upscaler", "off") or "off").strip().lower()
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
    return (Path(root) / "gow3_pc/fsr4_shaders/fsr4_model_v07_i8_native_1080_pre.spv").is_file()


def _fsr411_assets(root):
    # Marker of the extracted FSR 4.1.1 asset sets (tools/fsr4cap/extract.py).
    return (Path(root) / "gow3_pc/fsr4_411/t1080_m0/initializer.bin").is_file()


def _dlss_bridge(root):
    # Without the launcher DLL updater, both the bridge and NVIDIA's nvngx_dlss.dll have to be
    # installed next to the runtime.
    out = Path(root) / "gow3_pc/out"
    return (out / "gow3_dlss.dll").is_file() and (out / "nvngx_dlss.dll").is_file()


def upscaling_options(root):
    """Available unified Upscaling choices for the runtime installed under root."""
    options = [entry for entry in UPSCALING_LABELS[:3]]  # Off, FSR 1, FSR 3.1
    if _fsr4_assets(root):
        options.append(("fsr4", "FSR 4"))
    if _fsr411_assets(root):
        options.append(("fsr411", "FSR 4.1.1"))
    if _dlss_bridge(root):
        options.append(("dlss", "DLSS"))
    # XeSS is offered before the optional runtime is installed: without libxess.dll (or the
    # selected libxess-<version>.dll) the runtime reports why and falls back to FSR 3.1.
    options.append(("xess", "XeSS"))
    return options


def is_dlss45(version):
    """True for the DLSS 4.5 family (nvngx_dlss.dll file version 310.x)."""
    if not version:
        return False
    try:
        if isinstance(version, str):
            major = int(version.strip().split(".")[0])
        else:
            major = int(version[0])
    except (TypeError, ValueError, IndexError):
        return False
    return major == 310


def installed_dlss_path(root):
    return Path(root) / "gow3_pc/out/nvngx_dlss.dll"


def read_file_version(path):
    """The Windows file version of `path` as a tuple, or None (non-Windows, unreadable or no
    version resource). Uses version.dll's fixed file info, as Explorer's Details tab does."""
    if os.name != "nt":
        return None
    try:
        import ctypes
        from ctypes import wintypes

        version = ctypes.WinDLL("version", use_last_error=True)
        version.GetFileVersionInfoSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
        version.GetFileVersionInfoSizeW.restype = wintypes.DWORD
        version.GetFileVersionInfoW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                                ctypes.c_void_p]
        version.GetFileVersionInfoW.restype = wintypes.BOOL
        version.VerQueryValueW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR,
                                           ctypes.POINTER(ctypes.c_void_p),
                                           ctypes.POINTER(wintypes.UINT)]
        version.VerQueryValueW.restype = wintypes.BOOL
        handle = wintypes.DWORD(0)
        size = version.GetFileVersionInfoSizeW(str(path), ctypes.byref(handle))
        if not size:
            return None
        buffer = ctypes.create_string_buffer(size)
        if not version.GetFileVersionInfoW(str(path), 0, size, buffer):
            return None
        pointer = ctypes.c_void_p()
        length = wintypes.UINT(0)
        if not version.VerQueryValueW(buffer, "\\", ctypes.byref(pointer), ctypes.byref(length)):
            return None
        if not pointer.value or length.value < 16:
            return None
        # VS_FIXEDFILEINFO: dwSignature, dwStrucVersion, dwFileVersionMS, dwFileVersionLS, ...
        fixed = (ctypes.c_uint32 * 4).from_address(pointer.value)
        ms, ls = int(fixed[2]), int(fixed[3])
        return (ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF)
    except Exception:
        return None


def installed_dlss_version(root, read_version=None):
    """Win32 file version of the runtime's nvngx_dlss.dll, or None."""
    path = installed_dlss_path(root)
    if not path.is_file():
        return None
    reader = read_version or read_file_version
    try:
        return reader(path)
    except OSError:
        return None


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
