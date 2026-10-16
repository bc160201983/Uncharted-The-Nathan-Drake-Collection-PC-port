// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: NaN guard on float colour outputs, shared by the shader recompiler and the shader
// cache names. Adapted from spacepepperoni's bbport_nan_guard.h (Supermedo/uncharted_pc #109).
#pragma once

#include <cstdlib>

namespace Gow3NanGuard {

/// Colour outputs to float render targets: NaN becomes 0, so one bad pixel cannot grow into a
/// black 16x16 block through the games' tiled post-processing (Uncharted 2 on the Steam Deck,
/// RADV). GOW3_NAN_GUARD: 1 (default) NaN only, 2 also clamps +-Inf to the half-float range
/// (that broke Uncharted 1's lighting and fog: blue trees), 0 off.
inline int NanGuardMode() {
    static const int mode = [] {
        const char* env = std::getenv("GOW3_NAN_GUARD");
        return env && (env[0] == '0' || env[0] == '2') ? env[0] - '0' : 1;
    }();
    return mode;
}

inline bool ExportNanGuard() {
    return NanGuardMode() != 0;
}

/// Shaders compiled in each mode are cached apart.
inline const char* ShaderCacheSuffix() {
    return NanGuardMode() == 1 ? "_nan1" : NanGuardMode() == 2 ? "_nan2" : "";
}

} // namespace Gow3NanGuard
