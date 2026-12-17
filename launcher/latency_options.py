"""Single dynamic low-latency setting for the launcher: the GPU vendor's API only.

NVIDIA cards offer NVIDIA Reflex (VK_NV_low_latency2); AMD cards offer AMD Anti-Lag
(VK_AMD_anti_lag, off by default). The in-game Image tab shows the same single row for the
vendor API the running driver actually exposes.
"""

LATENCY_VENDORS = {
    "nvidia": {
        "key": "reflex",
        "label": "NVIDIA Reflex",
        "hint": "NVIDIA Reflex low-latency sleep before input sampling (VK_NV_low_latency2). "
                "Works with or without Frame Generation; Frame Generation enables it "
                "automatically when available.",
    },
    "amd": {
        "key": "anti_lag",
        "label": "AMD Anti-Lag",
        "hint": "AMD Anti-Lag (VK_AMD_anti_lag): software pacing and input-stage timing on "
                "drivers that offer the extension and feature. Independent of NVIDIA Reflex; "
                "off by default.",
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
    if any(token in text for token in ("intel", "iris", "uhd graphics", "hd graphics", "arc a",
                                       "arc b", "arc pro")):
        return "intel"
    return None


def latency_choice(gpu_name, supported_keys=("reflex", "anti_lag")):
    """The single latency row for a GPU, or None when its vendor API is not offered."""
    vendor = gpu_vendor(gpu_name)
    info = LATENCY_VENDORS.get(vendor)
    if info is None or info["key"] not in supported_keys:
        return None
    return {"vendor": vendor, **info}


def frame_gen_selected(ini):
    """True while a Frame Generation provider (DLSS or FSR 3) is selected."""
    value = str(ini.get("frame_gen", "0") or "0").strip().lower()
    return value in ("1", "2", "dlss", "fsr3")


def frame_gen_is_fsr3(ini):
    """True while AMD FSR 3 Frame Generation (2x only) is selected."""
    value = str(ini.get("frame_gen", "0") or "0").strip().lower()
    return value in ("2", "fsr3")


def reflex_locked(ini):
    """Reflex is forced on and its control disabled while Frame Generation is selected."""
    return frame_gen_selected(ini)
