# Intel XeSS SDK headers

Vendored from the official Intel XeSS SDK, tag `v3.0.2`
(<https://github.com/intel/xess/tree/v3.0.2>):

- `inc/xess/xess.h` — SPDX-License-Identifier: MIT
  (sha256 `98dc435f5aed252d83a161fc1f86223f20c67eb863214fe3b5cb215a3f6e3319`)
- `inc/xess/xess_vk.h` — SPDX-License-Identifier: MIT
  (sha256 `859086df3c531ceccab628b287f69bd9a4528045bcbdd8c639589082dcbf8977`)
- `LICENSE.txt` — the MIT license from those headers.

Only the public Super Resolution Vulkan declarations are vendored. The runtime
library (`libxess.dll`, from the SDK release asset `XeSS_SDK_3.0.2.zip`, sha256
`88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990`) is not
committed: `vk_xess.cpp` loads it with `LoadLibraryW` from next to
`gow3-probe.exe` and resolves its entry points with `GetProcAddress`.

XeSS Frame Generation (`libxess_fg.dll`, `inc/xess_fg/`) and XeLL
(`libxell.dll`, `inc/xell/xell_d3d12.h`) are DirectX 12-only in this SDK and
are therefore not part of the Vulkan renderer.
